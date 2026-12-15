/*
 * Realtek RTL8380M (rtl838x) switch SoC board
 *
 * A single-core big-endian MIPS32r2 SoC used in small managed switches, e.g.
 * the Zyxel GS1900-8 that OpenWrt targets.  There is no firmware to emulate:
 * the machine either loads the kernel image given with -kernel, or does what
 * the stock bootloader does, and loads the uImage from the flash's first
 * image slot -- on every reset, so that a reboot after a firmware update
 * starts the new firmware.  Teltonika's TSW2xx, the same SoC with the same
 * eight ports, keeps its firmware elsewhere in the flash; that is looked at
 * when the GS1900's slot is empty.
 *
 * The OpenWrt kernel carries its device tree appended to itself
 * (CONFIG_MIPS_RAW_APPENDED_DTB=y), so this board never builds or passes a
 * DTB.  That cuts both ways: the guest tells us nothing, and the addresses
 * below have to match the device tree inside the image exactly.
 *
 * The vendor firmware, a Linux 2.6.19 with Realtek's SDK in modules, has no
 * device tree at all and boots on the same machine.  It wants to be booted
 * from flash, with the chip it knows: see the flash-model property.
 *
 * HPE's Comware for the 1920 series is booted from the file its BootWare
 * would load, given to -kernel; that file is what tells the machine it is an
 * HPE 1920-8G, with that board's flash chip and straps.
 *
 * The one exception to "no firmware to emulate" is a flash that carries its
 * own bootloader and needs it, as the RTL8332M FE switch's does: its
 * firmware is a U-Boot standalone application that keeps calling back into
 * the preloader and U-Boot below it.  That flash is booted as the chip boots
 * it, from the reset vector, where its first 4 MiB are mapped.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/char/serial-mm.h"
#include "chardev/char.h"
#include "hw/core/boards.h"
#include "hw/core/clock.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/misc/unimp.h"
#include "hw/mips/mips.h"
#include "hw/mips/rtl838x.h"
#include "hw/ssi/ssi.h"
#include "exec/tb-flush.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/runstate.h"
#include "system/reset.h"
#include "system/system.h"
#include "elf.h"
#include "cpu.h"

#include <lzma.h>
#include <zlib.h>

/*
 * Legacy U-Boot image header.  OpenWrt's realtek images replace the magic
 * with a vendor value the stock bootloader looks for -- the device tree spells
 * it out as openwrt,ih-magic = <0x83800000> -- but the layout is unchanged.
 * The payload is not the kernel: it is OpenWrt's rt-loader with the
 * LZMA-compressed kernel appended, which relocates itself, decompresses and
 * jumps.  Running that as-is is the point, so that the shipped image boots
 * unmodified.  The vendor's images use the same magic around a gzip'ed
 * kernel, which the bootloader, and so this machine, inflates.  Teltonika's
 * RutOS images are a plain uImage around an LZMA kernel, with no rt-loader,
 * and get the same treatment.  Netgear's smart switches have a magic of
 * their own, "NGE " for the GS108Tv3 family, "NGG " for the GS110TUP's and
 * "NGC5" for the GS308T's, around an LZMA kernel.  ALLNET's
 * ALL-SG8208M, built by the same ODM as the GS1900-8, has 0x00000006 around
 * the same gzip'ed kernel.
 */
#define UIMAGE_MAGIC        0x27051956
#define UIMAGE_MAGIC_RTL    0x83800000
#define UIMAGE_MAGIC_NGE    0x4e474520
#define UIMAGE_MAGIC_NGG    0x4e474720
#define UIMAGE_MAGIC_NGC5   0x4e474335
#define UIMAGE_MAGIC_ALLNET 0x00000006
#define UIMAGE_HEADER_SIZE  64
#define UIMAGE_COMP_NONE    0
#define UIMAGE_COMP_GZIP    1
#define UIMAGE_COMP_LZMA    3
#define UIMAGE_TYPE_STANDALONE 1
/* Room to unpack a payload into; the kernels here are all under 8 MiB. */
#define UIMAGE_UNPACK_MAX   (32 * MiB)

/*
 * HPE's Comware firmware for the 1920 series, the .bin the switch keeps in
 * its file system as main.bin.  It starts with a table of segments --
 * BootWare's two halves and the application -- and BootWare boots the last:
 * a header, then a 7-Zip archive holding one LZMA-compressed file, a raw
 * image for 0x80100000 that begins with its own entry stub.  The machine
 * does the same, so the file can be given to -kernel as it is.
 */
#define CMW_SEG_COUNT       0x04    /* how many entries the table has */
#define CMW_SEG_TABLE       0x20
#define CMW_SEG_ENTRY_SIZE  0x18    /* type, offset, size, then checksums */
#define CMW_SEG_MAX         8
#define CMW_SEG_APP         0x04000000
#define CMW_SEG_HEADER_SIZE 0x154

/*
 * What an HPE 1920-8G has that the GS1900-8 does not: a 32 MiB flash, which
 * its straps have addressed with four bytes, and two SFP cages behind the
 * SerDes, which they set to fibre.
 */
#define HPE_INT_MODE_CTRL   0x9

/* Where the stack a bootloader would leave is: this far below the top of RAM. */
#define RTL838X_BOOT_STACK_GAP  (1 * MiB)

/*
 * 7-Zip, as far as Comware's archives need it: a 32-byte signature header
 * pointing at a plain header that describes one packed stream and one LZMA
 * coder.  Anything else is refused.
 */
#define SZ_SIG_HEADER_SIZE  32
#define SZ_END              0x00
#define SZ_HEADER           0x01
#define SZ_MAIN_STREAMS     0x04
#define SZ_PACK_INFO        0x06
#define SZ_UNPACK_INFO      0x07
#define SZ_SIZE             0x09
#define SZ_CRC              0x0a
#define SZ_FOLDER           0x0b
#define SZ_UNPACK_SIZE      0x0c
#define SZ_LZMA_PROPS_SIZE  5

static const uint8_t sz_signature[6] = { '7', 'z', 0xbc, 0xaf, 0x27, 0x1c };
static const uint8_t sz_lzma_id[3] = { 0x03, 0x01, 0x01 };

/*
 * Where the stock bootloaders keep their environment: the GS1900's at
 * 0x40000, the TSW2xx's and the ALL-SG8208M's at 0x80000, the GS108Tv3's at
 * 0xe0000.  64 KiB each, a CRC32 of the rest first.
 */
#define UBOOT_ENV_SIZE      0x10000
static const uint32_t uboot_env_offsets[] = { 0x40000, 0x80000, 0xe0000 };

struct RTL838xMachineState {
    MachineState parent_obj;

    char *flash_model;
    bool rtl8332m;          /* the RTL8332M FE switch, whatever it boots */
    uint32_t ext_wdt_ms;    /* its external watchdog's timeout, 0: none */
};

#define TYPE_RTL838X_MACHINE MACHINE_TYPE_NAME("rtl838x")
OBJECT_DECLARE_SIMPLE_TYPE(RTL838xMachineState, RTL838X_MACHINE)

typedef struct ResetData {
    MIPSCPU *cpu;
    uint64_t vector;
    uint64_t sp;
    BlockBackend *flash;    /* boot from here, when there is no -kernel */
    const char *cmdline;    /* -append, handed over as U-Boot does */
    hwaddr args;            /* where its argv goes */
    bool bootloader;        /* the flash's own bootloader runs: hand over nothing */
} ResetData;

static uint64_t rtl838x_load_flash(BlockBackend *blk, Error **errp);

/*
 * The kernel command line as Realtek's U-Boot passes it: a0 the argument
 * count, a1 an argv whose first entry is empty and whose others are the
 * words of the line, all in RAM above the boot stack.  The vendor kernels
 * append these words to the command line built into them; that is how
 * their bootloaders hand over board data such as Cameo's "magicid".  Without
 * -append the registers stay zero, as before.
 */
#define RTL838X_ARGS_MAX    32

static void rtl838x_write_args(ResetData *s, CPUMIPSState *env)
{
    g_auto(GStrv) words = g_strsplit_set(s->cmdline, " ", -1);
    uint32_t argv[RTL838X_ARGS_MAX];
    hwaddr strings = s->args + sizeof(argv);
    unsigned argc = 1;

    argv[0] = cpu_to_be32(cpu_mips_phys_to_kseg0(NULL, strings));
    address_space_write(&address_space_memory, strings,
                        MEMTXATTRS_UNSPECIFIED, "", 1);
    strings++;
    for (char **w = words; *w && argc < RTL838X_ARGS_MAX - 1; w++) {
        size_t len = strlen(*w) + 1;

        if (len == 1) {
            continue;
        }
        argv[argc++] = cpu_to_be32(cpu_mips_phys_to_kseg0(NULL, strings));
        address_space_write(&address_space_memory, strings,
                            MEMTXATTRS_UNSPECIFIED, *w, len);
        strings += len;
    }
    argv[argc] = 0;
    address_space_write(&address_space_memory, s->args,
                        MEMTXATTRS_UNSPECIFIED, argv,
                        (argc + 1) * sizeof(argv[0]));
    env->active_tc.gpr[4] = argc;
    env->active_tc.gpr[5] = cpu_mips_phys_to_kseg0(NULL, s->args);
}

static void main_cpu_reset(void *opaque)
{
    ResetData *s = opaque;
    CPUMIPSState *env = &s->cpu->env;

    if (s->flash) {
        Error *err = NULL;

        s->vector = rtl838x_load_flash(s->flash, &err);
        if (err) {
            /* The stock bootloader would stop at its prompt; stop instead. */
            error_report_err(err);
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        }
    }

    cpu_reset(CPU(s->cpu));
    /*
     * Forget the code the previous boot ran.  Its translations are still
     * cached, so every page they came from is write-protected for TCG, and
     * the next boot, which rewrites that memory from rt-loader onwards,
     * takes the slow path on every store: freeing the kernel's init memory
     * alone took over ten seconds after a reboot.
     */
    queue_tb_flush(CPU(s->cpu));
    if (s->bootloader) {
        /* The CPU starts at its reset vector, in the flash, as it does. */
        return;
    }
    env->active_tc.PC = s->vector & ~(target_ulong)1;

    /*
     * Leave the argument registers clear.  The generic MIPS platform treats
     * a0 == -2 as a UHI handoff and would then follow a1 as a DTB pointer;
     * with them zeroed it falls through to the appended DTB, which is what
     * this image expects.
     */
    env->active_tc.gpr[4] = 0;
    env->active_tc.gpr[5] = 0;
    env->active_tc.gpr[6] = 0;
    env->active_tc.gpr[7] = 0;
    if (s->cmdline && *s->cmdline) {
        rtl838x_write_args(s, env);
    }

    /*
     * A stack, as a bootloader leaves one behind.  Linux sets up its own
     * before it uses one; Comware's entry stub saves a register to it first
     * thing, and with sp at zero that is an address error.
     */
    env->active_tc.gpr[29] = s->sp;
}

static uint32_t be32_at(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

/*
 * What the RTL8231's pins read on the Netgear board a firmware is run as,
 * by its magic; 0 if the magic is not Netgear's.  Each firmware is shared
 * by two or three models, told apart by the board ID on the expander, and
 * the machine is the first of them: a GS108Tv3, a GS110TUP or a GS308T.
 */
static uint64_t rtl838x_netgear_straps(uint32_t magic)
{
    switch (magic) {
    case UIMAGE_MAGIC_NGE:
        return RTL838X_RTL8231_GS108TV3;
    case UIMAGE_MAGIC_NGG:
        return RTL838X_RTL8231_GS110TUP;
    case UIMAGE_MAGIC_NGC5:
        return RTL838X_RTL8231_GS308T;
    default:
        return 0;
    }
}

static bool rtl838x_is_netgear(uint32_t magic)
{
    return rtl838x_netgear_straps(magic) != 0;
}

/*
 * ALLNET's magic is too weak to go by alone, and the Senao boards (EnGenius,
 * Open Mesh / Datto) store a board id where the magic goes, so for anything
 * but the known magics the header has to check out as well: the uImage CRC
 * over the header with the CRC field zeroed.
 */
static bool rtl838x_is_uimage(const uint8_t *hdr)
{
    uint32_t magic = be32_at(hdr);
    uint8_t copy[UIMAGE_HEADER_SIZE];

    if (magic == UIMAGE_MAGIC || magic == UIMAGE_MAGIC_RTL ||
        rtl838x_is_netgear(magic)) {
        return true;
    }
    memcpy(copy, hdr, sizeof(copy));
    memset(copy + 4, 0, 4);
    return crc32(0, copy, sizeof(copy)) == be32_at(hdr + 4);
}

/*
 * Whether the flash boots by itself: the firmware it holds is a U-Boot
 * standalone application, which runs on top of its bootloader and calls back
 * into it -- so that bootloader has to be there and run -- and the start of
 * the flash is not erased.  The images mkflash writes hold kernels and at
 * most a version string where the bootloader goes, and never qualify.
 */
static bool rtl838x_flash_has_bootloader(BlockBackend *blk,
                                         const uint8_t hdr[UIMAGE_HEADER_SIZE])
{
    uint8_t first[4];

    return hdr[30] == UIMAGE_TYPE_STANDALONE &&
           blk_pread(blk, 0, sizeof(first), first, 0) >= 0 &&
           be32_at(first) != 0xffffffff;
}

/*
 * What the bootloader does with "ethaddr": it programs the switch's MAC
 * address registers with it, and the firmware takes its own address from
 * there.  Teltonika's relies on that address being the device's, which its
 * bridge also uses: the driver installs the one it found as the static L2
 * entry that brings frames for the switch itself to the CPU.  Returns false
 * if the flash holds no environment with a usable ethaddr.
 */
static bool rtl838x_flash_ethaddr(BlockBackend *blk, MACAddr *mac)
{
    g_autofree uint8_t *env = g_malloc(UBOOT_ENV_SIZE + 1);

    for (unsigned i = 0; i < ARRAY_SIZE(uboot_env_offsets); i++) {
        const char *var;

        if (blk_pread(blk, uboot_env_offsets[i], UBOOT_ENV_SIZE, env, 0) < 0 ||
            be32_at(env) != crc32(0, env + 4, UBOOT_ENV_SIZE - 4)) {
            continue;
        }
        env[UBOOT_ENV_SIZE] = 0;
        for (var = (char *)env + 4; *var; var += strlen(var) + 1) {
            unsigned a[6];

            if (sscanf(var, "ethaddr=%x:%x:%x:%x:%x:%x", &a[0], &a[1],
                       &a[2], &a[3], &a[4], &a[5]) == 6) {
                for (unsigned b = 0; b < 6; b++) {
                    mac->a[b] = a[b];
                }
                return !(mac->a[0] & 1);
            }
        }
    }
    return false;
}

/*
 * Checks a legacy uImage header against the size of what it came from.
 * Returns the payload size, or 0 with errp set.
 */
static uint32_t rtl838x_check_uimage(const uint8_t *hdr, uint64_t len,
                                     const char *what, Error **errp)
{
    uint32_t payload = be32_at(hdr + 12);

    if (payload > len - UIMAGE_HEADER_SIZE) {
        error_setg(errp, "uImage in %s is truncated: header claims %u bytes",
                   what, payload);
        return 0;
    }
    if (hdr[31] != UIMAGE_COMP_NONE && hdr[31] != UIMAGE_COMP_GZIP &&
        hdr[31] != UIMAGE_COMP_LZMA) {
        error_setg(errp, "uImage in %s has a compressed payload (type %u); "
                   "only uncompressed, gzip and lzma payloads are supported",
                   what, hdr[31]);
        return 0;
    }
    return payload;
}

/*
 * An LZMA payload, as U-Boot's bootm takes it: the 13-byte header of the
 * "alone" format, then the stream.  Returns the unpacked size, or -1.
 */
static ssize_t rtl838x_unlzma(uint8_t *out, size_t out_size,
                              const uint8_t *in, size_t in_size)
{
    lzma_stream strm = LZMA_STREAM_INIT;
    lzma_ret ret;

    if (lzma_alone_decoder(&strm, UINT64_MAX) != LZMA_OK) {
        return -1;
    }
    strm.next_in = in;
    strm.avail_in = in_size;
    strm.next_out = out;
    strm.avail_out = out_size;
    ret = lzma_code(&strm, LZMA_FINISH);
    lzma_end(&strm);
    return ret == LZMA_STREAM_END ? (ssize_t)strm.total_out : -1;
}

/*
 * What the bootloader's bootm does with the payload before jumping to it.
 * OpenWrt's is the uncompressed rt-loader and is used as it is; the vendor
 * firmware's is a gzip'ed kernel and Teltonika's an LZMA one, which the
 * bootloader unpacks to the load address.  Returns the bytes to place
 * there, which the caller frees.
 */
static uint8_t *rtl838x_unpack_uimage(const uint8_t *hdr, const uint8_t *payload,
                                      uint32_t *size, const char *what,
                                      Error **errp)
{
    g_autofree uint8_t *out = NULL;
    ssize_t len;

    if (hdr[31] == UIMAGE_COMP_NONE) {
        return g_memdup2(payload, *size);
    }

    out = g_malloc(UIMAGE_UNPACK_MAX);
    if (hdr[31] == UIMAGE_COMP_LZMA) {
        len = rtl838x_unlzma(out, UIMAGE_UNPACK_MAX, payload, *size);
    } else {
        len = gunzip(out, UIMAGE_UNPACK_MAX, (uint8_t *)payload, *size);
    }
    if (len < 0) {
        error_setg(errp, "could not unpack the uImage in %s", what);
        return NULL;
    }
    *size = len;
    return g_realloc(g_steal_pointer(&out), len);
}

/*
 * Where in the flash the firmware is: the GS1900's first image slot, else
 * the TSW2xx's, else the GS108Tv3's, else the ALL-SG8208M's, with its uImage
 * header in hdr.  0 if none holds one.
 */
static uint32_t rtl838x_flash_slot(BlockBackend *blk,
                                   uint8_t hdr[UIMAGE_HEADER_SIZE])
{
    static const uint32_t slots[] = {
        RTL838X_FLASH_FIRMWARE, RTL838X_FLASH_FIRMWARE_TSW,
        RTL838X_FLASH_FIRMWARE_NETGEAR, RTL838X_FLASH_FIRMWARE_ALLNET,
        /*
         * Last: a Senao image carries a board id, not a dedicated magic, so
         * it is recognised only by its slot and a valid header CRC.  The
         * other slots are empty in a Senao flash, so this never pre-empts a
         * board that keeps its firmware lower down.
         */
        RTL838X_FLASH_FIRMWARE_SENAO,
    };

    for (unsigned i = 0; i < ARRAY_SIZE(slots); i++) {
        if (blk_pread(blk, slots[i], UIMAGE_HEADER_SIZE, hdr, 0) < 0) {
            continue;
        }
        if (rtl838x_is_uimage(hdr)) {
            return slots[i];
        }
    }
    return 0;
}

/*
 * The stock bootloader's part: the uImage at the start of the flash's first
 * image slot, copied to its load address.  Reads the flash through the
 * block layer, so a firmware update the guest wrote is what the next reset
 * boots.  Returns the entry point.
 */
static uint64_t rtl838x_load_flash(BlockBackend *blk, Error **errp)
{
    uint8_t hdr[UIMAGE_HEADER_SIZE];
    g_autofree uint8_t *payload = NULL;
    g_autofree uint8_t *image = NULL;
    uint32_t size, slot;
    uint64_t load, ep;

    /* Writes the flash model has started but not finished. */
    blk_drain(blk);

    slot = rtl838x_flash_slot(blk, hdr);
    if (!slot) {
        error_setg(errp, "no uImage in flash at 0x%x, 0x%x, 0x%x, 0x%x or "
                   "0x%x: nothing to boot; install a firmware first, or boot "
                   "one with -kernel", RTL838X_FLASH_FIRMWARE,
                   RTL838X_FLASH_FIRMWARE_TSW, RTL838X_FLASH_FIRMWARE_NETGEAR,
                   RTL838X_FLASH_FIRMWARE_ALLNET, RTL838X_FLASH_FIRMWARE_SENAO);
        return 0;
    }
    size = rtl838x_check_uimage(hdr, blk_getlength(blk) - slot, "flash",
                                errp);
    if (!size) {
        return 0;
    }
    load = be32_at(hdr + 16);
    ep = be32_at(hdr + 20);

    payload = g_malloc(size);
    if (blk_pread(blk, slot + UIMAGE_HEADER_SIZE, size, payload, 0) < 0) {
        error_setg(errp, "could not read the flash");
        return 0;
    }
    image = rtl838x_unpack_uimage(hdr, payload, &size, "flash", errp);
    if (!image) {
        return 0;
    }
    address_space_write(&address_space_memory,
                        cpu_mips_kseg0_to_phys(NULL, load),
                        MEMTXATTRS_UNSPECIFIED, image, size);
    return ep;
}

/*
 * Where the application's archive starts in a Comware .bin, with its length
 * in *app_len, or NULL if buf is no such file.
 */
static const uint8_t *rtl838x_comware_app(const uint8_t *buf, size_t len,
                                          size_t *app_len)
{
    uint32_t count;

    if (len < CMW_SEG_TABLE) {
        return NULL;
    }
    count = be32_at(buf + CMW_SEG_COUNT);
    if (count > CMW_SEG_MAX ||
        len < CMW_SEG_TABLE + count * CMW_SEG_ENTRY_SIZE) {
        return NULL;
    }
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = buf + CMW_SEG_TABLE + i * CMW_SEG_ENTRY_SIZE;
        uint64_t off = be32_at(e + 4);
        uint64_t size = be32_at(e + 8);

        if (be32_at(e) != CMW_SEG_APP || off + size > len ||
            size < CMW_SEG_HEADER_SIZE + SZ_SIG_HEADER_SIZE ||
            memcmp(buf + off + CMW_SEG_HEADER_SIZE, sz_signature,
                   sizeof(sz_signature))) {
            continue;
        }
        *app_len = size - CMW_SEG_HEADER_SIZE;
        return buf + off + CMW_SEG_HEADER_SIZE;
    }
    return NULL;
}

typedef struct SzReader {
    const uint8_t *p, *end;
    bool bad;
} SzReader;

static uint8_t sz_byte(SzReader *r)
{
    if (r->p >= r->end) {
        r->bad = true;
        return 0;
    }
    return *r->p++;
}

/*
 * 7-Zip's numbers: the leading ones of the first byte count the bytes that
 * follow, least significant first, and what is left of it goes on top.
 */
static uint64_t sz_number(SzReader *r)
{
    uint8_t first = sz_byte(r);
    uint64_t value = 0;

    for (unsigned i = 0; i < 8; i++) {
        uint8_t mask = 0x80 >> i;

        if (!(first & mask)) {
            return value | ((uint64_t)(first & (mask - 1)) << (8 * i));
        }
        value |= (uint64_t)sz_byte(r) << (8 * i);
    }
    return value;
}

/*
 * The one file in a Comware archive, unpacked; its size goes to *size.  At
 * most max bytes, or NULL with errp set.
 */
static uint8_t *rtl838x_unpack_7z(const uint8_t *buf, size_t len, size_t max,
                                  size_t *size, const char *what, Error **errp)
{
    uint8_t props[SZ_LZMA_PROPS_SIZE], id[sizeof(sz_lzma_id)];
    uint64_t next_off, next_len, pack_pos, pack_len, unpack_len;
    g_autofree uint8_t *alone = NULL;
    g_autofree uint8_t *out = NULL;
    SzReader r;
    uint8_t b;

    if (len < SZ_SIG_HEADER_SIZE) {
        goto bad;
    }
    next_off = ldq_le_p(buf + 12);
    next_len = ldq_le_p(buf + 20);
    if (next_off > len - SZ_SIG_HEADER_SIZE ||
        next_len > len - SZ_SIG_HEADER_SIZE - next_off) {
        goto bad;
    }
    r.p = buf + SZ_SIG_HEADER_SIZE + next_off;
    r.end = r.p + next_len;
    r.bad = false;

    /* One packed stream, its size, and perhaps its CRC. */
    if (sz_byte(&r) != SZ_HEADER || sz_byte(&r) != SZ_MAIN_STREAMS ||
        sz_byte(&r) != SZ_PACK_INFO) {
        goto bad;
    }
    pack_pos = sz_number(&r);
    if (sz_number(&r) != 1 || sz_byte(&r) != SZ_SIZE) {
        goto bad;
    }
    pack_len = sz_number(&r);
    b = sz_byte(&r);
    if (b == SZ_CRC) {
        if (sz_byte(&r) != 1) {
            goto bad;
        }
        for (unsigned i = 0; i < 4; i++) {
            sz_byte(&r);
        }
        b = sz_byte(&r);
    }
    if (b != SZ_END) {
        goto bad;
    }

    /* One folder of one coder, LZMA, with its five bytes of properties. */
    if (sz_byte(&r) != SZ_UNPACK_INFO || sz_byte(&r) != SZ_FOLDER ||
        sz_number(&r) != 1 || sz_byte(&r) != 0 || sz_number(&r) != 1 ||
        sz_byte(&r) != (0x20 | sizeof(sz_lzma_id))) {
        goto bad;
    }
    for (unsigned i = 0; i < sizeof(id); i++) {
        id[i] = sz_byte(&r);
    }
    if (memcmp(id, sz_lzma_id, sizeof(id)) ||
        sz_number(&r) != SZ_LZMA_PROPS_SIZE) {
        goto bad;
    }
    for (unsigned i = 0; i < sizeof(props); i++) {
        props[i] = sz_byte(&r);
    }
    if (sz_byte(&r) != SZ_UNPACK_SIZE) {
        goto bad;
    }
    unpack_len = sz_number(&r);
    if (r.bad || pack_pos > len - SZ_SIG_HEADER_SIZE ||
        pack_len > len - SZ_SIG_HEADER_SIZE - pack_pos) {
        goto bad;
    }
    if (unpack_len > max) {
        error_setg(errp, "the application in %s is %" PRIu64 " bytes, more "
                   "than fits in RAM", what, unpack_len);
        return NULL;
    }

    /* The stream as LZMA's "alone" format has it: properties, size, data. */
    alone = g_malloc(SZ_LZMA_PROPS_SIZE + 8 + pack_len);
    memcpy(alone, props, SZ_LZMA_PROPS_SIZE);
    stq_le_p(alone + SZ_LZMA_PROPS_SIZE, unpack_len);
    memcpy(alone + SZ_LZMA_PROPS_SIZE + 8,
           buf + SZ_SIG_HEADER_SIZE + pack_pos, pack_len);
    out = g_malloc(unpack_len);
    if (rtl838x_unlzma(out, unpack_len, alone, SZ_LZMA_PROPS_SIZE + 8 +
                       pack_len) != unpack_len) {
        error_setg(errp, "could not unpack the application in %s", what);
        return NULL;
    }
    *size = unpack_len;
    return g_steal_pointer(&out);

bad:
    error_setg(errp, "the application in %s is not a 7-Zip archive of the "
               "kind Comware uses", what);
    return NULL;
}

/*
 * Accepts, in order of preference: a uImage (any of the magics), HPE's Comware
 * .bin, an ELF vmlinux, or a raw kernel binary.  buf holds the file.
 * Returns the entry point.
 */
static uint64_t rtl838x_load_kernel(MachineState *machine, const char *buf,
                                    gsize len)
{
    const char *filename = machine->kernel_filename;
    const uint8_t *app;
    size_t app_len;
    uint64_t entry;
    ssize_t size;

    if (len >= UIMAGE_HEADER_SIZE) {
        const uint8_t *hdr = (const uint8_t *)buf;

        if (rtl838x_is_uimage(hdr)) {
            uint64_t load = be32_at(hdr + 16);
            uint64_t ep = be32_at(hdr + 20);
            g_autofree char *name = g_strndup(buf + 32, 32);
            uint32_t payload = rtl838x_check_uimage(hdr, len, filename,
                                                    &error_fatal);
            g_autofree uint8_t *image =
                rtl838x_unpack_uimage(hdr, hdr + UIMAGE_HEADER_SIZE, &payload,
                                      filename, &error_fatal);

            info_report("loading uImage '%s' (%u bytes) at 0x%" PRIx64
                        ", entry 0x%" PRIx64, name, payload, load, ep);
            rom_add_blob_fixed("rtl838x.kernel", image, payload,
                               cpu_mips_kseg0_to_phys(NULL, load));
            return ep;
        }
    }

    app = rtl838x_comware_app((const uint8_t *)buf, len, &app_len);
    if (app) {
        hwaddr load = cpu_mips_kseg0_to_phys(NULL, RTL838X_KERNEL_LOAD);
        size_t image_len = 0;
        g_autofree uint8_t *image =
            rtl838x_unpack_7z(app, app_len,
                              machine->ram_size - RTL838X_BOOT_STACK_GAP - load,
                              &image_len, filename, &error_fatal);

        info_report("loading Comware application (%zu bytes) at 0x%x",
                    image_len, RTL838X_KERNEL_LOAD);
        rom_add_blob_fixed("rtl838x.kernel", image, image_len, load);
        return RTL838X_KERNEL_LOAD;
    }

    size = load_elf(filename, NULL, cpu_mips_kseg0_to_phys, NULL, &entry, NULL,
                    NULL, NULL, ELFDATA2MSB, EM_MIPS, 1, 0);
    if (size >= 0) {
        return entry;
    }

    /* A raw kernel binary, as produced by unpacking the vendor image. */
    rom_add_blob_fixed("rtl838x.kernel", buf, len,
                       cpu_mips_kseg0_to_phys(NULL, RTL838X_KERNEL_LOAD));
    return RTL838X_KERNEL_LOAD;
}

static void rtl838x_init(MachineState *machine)
{
    RTL838xMachineState *rms = RTL838X_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *sram = g_new(MemoryRegion, 1);
    MemoryRegion *sram_alias = g_new(MemoryRegion, 1);
    ResetData *reset_info;
    DeviceState *intc, *dev, *flash, *gpio;
    DriveInfo *flash_dinfo;
    g_autofree char *kernel = NULL;
    gsize kernel_len = 0;
    const char *flash_model;
    size_t app_len;
    bool hpe = false;
    uint64_t netgear = 0;           /* the RTL8231's straps, for Netgear's */
    bool allnet = false;
    bool senao = false;             /* an EnGenius / Open Mesh board */
    bool rtl8332m = rms->rtl8332m;  /* the RTL8332M FE switch */
    bool own_bootloader = false;    /* its flash dump, booted from reset */
    uint32_t flash_slot = 0;
    MACAddr mac;
    MIPSCPU *cpu;
    CPUMIPSState *env;
    Clock *cpuclk;
    Chardev *uart1;

    /*
     * The kernel image first: HPE's Comware is what makes this an HPE
     * 1920-8G rather than a GS1900-8, and the flash and the switch are
     * built accordingly.
     */
    if (machine->kernel_filename) {
        g_autoptr(GError) gerr = NULL;

        if (!g_file_get_contents(machine->kernel_filename, &kernel,
                                 &kernel_len, &gerr)) {
            error_report("could not read kernel '%s': %s",
                         machine->kernel_filename, gerr->message);
            exit(1);
        }
        hpe = rtl838x_comware_app((const uint8_t *)kernel, kernel_len,
                                  &app_len) != NULL;
        if (kernel_len >= UIMAGE_HEADER_SIZE) {
            netgear = rtl838x_netgear_straps(be32_at((const uint8_t *)kernel));
        }
        allnet = kernel_len >= UIMAGE_HEADER_SIZE &&
                 be32_at((const uint8_t *)kernel) == UIMAGE_MAGIC_ALLNET &&
                 rtl838x_is_uimage((const uint8_t *)kernel);
    }

    /*
     * Then the flash: which slot holds a firmware says which board this is
     * when there is no kernel.  The firmware where the TSW2xx keeps it makes
     * a TSW2xx; Netgear's makes a GS108Tv3, ALLNET's an ALL-SG8208M, and the
     * "RUNTIME" slot a Senao board (EnGenius, Open Mesh / Datto).
     */
    flash_dinfo = drive_get(IF_MTD, 0, 0);
    if (flash_dinfo) {
        uint8_t hdr[UIMAGE_HEADER_SIZE];

        flash_slot = rtl838x_flash_slot(blk_by_legacy_dinfo(flash_dinfo), hdr);
        if (!machine->kernel_filename && flash_slot) {
            netgear = rtl838x_netgear_straps(be32_at(hdr));
            allnet = flash_slot == RTL838X_FLASH_FIRMWARE_ALLNET;
            senao = flash_slot == RTL838X_FLASH_FIRMWARE_SENAO;
            own_bootloader = rtl838x_flash_has_bootloader(
                blk_by_legacy_dinfo(flash_dinfo), hdr);
            rtl8332m |= own_bootloader;
        }
    }

    cpuclk = clock_new(OBJECT(machine), "cpu-refclk");
    clock_set_hz(cpuclk, RTL838X_CPU_HZ);

    cpu = mips_cpu_create_with_clock(machine->cpu_type, cpuclk, true);
    env = &cpu->env;

    reset_info = g_new0(ResetData, 1);
    reset_info->cpu = cpu;
    reset_info->vector = env->active_tc.PC;
    reset_info->sp = cpu_mips_phys_to_kseg0(NULL, machine->ram_size -
                                            RTL838X_BOOT_STACK_GAP);
    reset_info->cmdline = machine->kernel_cmdline;
    reset_info->args = machine->ram_size - RTL838X_BOOT_STACK_GAP;
    qemu_register_reset(main_cpu_reset, reset_info);

    memory_region_add_subregion(sysmem, RTL838X_RAM_BASE, machine->ram);

    /*
     * On-chip SRAM.  The device tree places it at 0x9f000000, but the clock
     * driver's rate-setting path hands that address straight to a pointer,
     * which on a 32-bit MIPS lands in KSEG0 at 0x1f000000 instead, so back
     * both addresses with the same memory.
     */
    memory_region_init_ram(sram, NULL, "rtl838x.sram", RTL838X_SRAM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, RTL838X_SRAM_BASE, sram);
    memory_region_init_alias(sram_alias, NULL, "rtl838x.sram-kseg0", sram, 0,
                             RTL838X_SRAM_SIZE);
    memory_region_add_subregion(sysmem, RTL838X_SRAM_KSEG0, sram_alias);

    cpu_mips_irq_init_cpu(cpu);
    cpu_mips_clock_init(cpu);

    /* Catch-alls, so a stray poke is logged with -d unimp instead of read as 0. */
    create_unimplemented_device("rtl838x.soc", RTL838X_SOC_BASE,
                                RTL838X_SOC_SIZE);

    intc = qdev_new(TYPE_RTL838X_INTC);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(intc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(intc), 0, RTL838X_INTC_BASE);
    for (unsigned i = 0; i < RTL838X_INTC_NUM_OUT; i++) {
        /* Output i drives MIPS IP(i + 2), i.e. hardware interrupt i. */
        sysbus_connect_irq(SYS_BUS_DEVICE(intc), i, env->irq[i + 2]);
    }

    dev = qdev_new(TYPE_RTL838X_SOCMISC);
    if (rtl8332m) {
        qdev_prop_set_uint32(dev, "cpu-id", RTL838X_CPU_ID_RTL8332M);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, RTL838X_MC_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, RTL838X_FLASH_WINDOW);
    /*
     * And the start of it at the reset vector.  Code runs from there only
     * until a bootloader has copied itself somewhere faster; TCG executes
     * it a load at a time, through the flash window.
     */
    {
        MemoryRegion *boot = g_new(MemoryRegion, 1);

        memory_region_init_alias(boot, NULL, "rtl838x.boot-window",
                                 sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 1),
                                 0, RTL838X_BOOT_WINDOW_SIZE);
        memory_region_add_subregion(sysmem, RTL838X_BOOT_WINDOW, boot);
    }

    /*
     * The SPI-NOR flash on chip select 0 of the controller in that window,
     * backed by "-drive if=mtd" when there is one.
     */
    flash_model = rms->flash_model ? rms->flash_model
                : hpe || netgear || senao ? RTL838X_FLASH_TYPE_32M
                : own_bootloader ? RTL838X_FLASH_TYPE_RTL8332M
                : RTL838X_FLASH_TYPE;
    if (!object_class_by_name(flash_model)) {
        error_report("flash-model '%s' is not a flash chip QEMU models",
                     flash_model);
        exit(1);
    }
    flash = qdev_new(flash_model);
    if (flash_dinfo) {
        qdev_prop_set_drive_err(flash, "drive",
                                blk_by_legacy_dinfo(flash_dinfo), &error_fatal);
    }
    qdev_realize_and_unref(flash, qdev_get_child_bus(dev, "spi"), &error_fatal);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in_named(flash, SSI_GPIO_CS, 0));

    dev = qdev_new(TYPE_RTL838X_TIMER);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, RTL838X_TIMER_BASE);
    static const int timer_irq[RTL838X_TIMER_BANKS] = {
        RTL838X_IRQ_TIMER0, RTL838X_IRQ_TIMER1, RTL838X_IRQ_TIMER2,
        RTL838X_IRQ_TIMER3, RTL838X_IRQ_TIMER4,
    };
    for (unsigned i = 0; i < RTL838X_TIMER_BANKS; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), i,
                           qdev_get_gpio_in(intc, timer_irq[i]));
    }

    dev = qdev_new(TYPE_RTL838X_WDT);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, RTL838X_WDT_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(intc, RTL838X_IRQ_WDT_PHASE1));
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1,
                       qdev_get_gpio_in(intc, RTL838X_IRQ_WDT_PHASE2));

    dev = qdev_new(TYPE_RTL838X_GPIO);
    /*
     * What hangs off the GPIO lines.  The TSW2xx pulls its lines up; the
     * GS108Tv3 its reset button, and it has the RTL8231 Netgear's firmware
     * reads its model from.  The ALL-SG8208M has an RTL8231 too, with its
     * reset button on pin 3, active low.  See rtl838x_gpio.c.  The GS1900
     * is left as it was.
     */
    if (flash_slot == RTL838X_FLASH_FIRMWARE_TSW) {
        qdev_prop_set_uint32(dev, "pull-ups", RTL838X_GPIO_TSW_PULLUPS);
    }
    if (netgear) {
        qdev_prop_set_uint32(dev, "pull-ups", RTL838X_GPIO_GS108TV3_PULLUPS);
        qdev_prop_set_bit(dev, "rtl8231", true);
        qdev_prop_set_uint64(dev, "rtl8231-straps", netgear);
    }
    if (allnet) {
        qdev_prop_set_bit(dev, "rtl8231", true);
        qdev_prop_set_uint64(dev, "rtl8231-straps", RTL838X_RTL8231_ALLNET);
    }
    if (senao) {
        /*
         * Senao's board.ko drives an RTL8231 to set up the LEDs; without it
         * the board-vendor module never finishes.  The board id it reads
         * from the expander does not matter to the firmware here, so the
         * straps are left at zero.
         */
        qdev_prop_set_bit(dev, "rtl8231", true);
    }
    if (rtl8332m) {
        /*
         * The RTL8332M FE switch reads its two power inputs off an RTL8231,
         * and polls its reset button on line B6, active low.
         */
        qdev_prop_set_uint32(dev, "pull-ups", RTL838X_GPIO_RTL8332M_PULLUPS);
        qdev_prop_set_bit(dev, "rtl8231", true);
        qdev_prop_set_uint64(dev, "rtl8231-straps", RTL838X_RTL8231_ALLNET);
    }
    if (rms->rtl8332m) {
        /*
         * And for a firmware booted without the switch's own bootloader
         * underneath, as OpenWrt is with -kernel or from the flash: the
         * JTAG pins its reset button and "reset-mac" line are on, and the
         * external watchdog, armed from power-on, so here from the moment
         * the machine hands over -- U-Boot's bootm, on the board.  Neither
         * is there for the flash dump, whose bootloader has not been run
         * against them.
         */
        qdev_prop_set_uint32(dev, "jtag-lines", RTL838X_GPIO_RTL8332M_JTAG);
        if (rms->ext_wdt_ms) {
            qdev_prop_set_int32(dev, "wdt-line", RTL838X_GPIO_RTL8332M_WDT);
            qdev_prop_set_uint32(dev, "wdt-timeout-ms", rms->ext_wdt_ms);
        }
    }
    /* /machine/gpio, for qom-get of the watchdog's figures */
    object_property_add_child(OBJECT(machine), "gpio", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, RTL838X_GPIO_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(intc, RTL838X_IRQ_GPIO));
    gpio = dev;

    /*
     * The switch core, and with it the CPU-port DMA engine: the device tree
     * gives the ethernet node no reg of its own, so both live in this one
     * window -- but not on one interrupt.  The core raises INTC 20 when a link
     * changes, the DMA engine INTC 24 when a ring needs attention.
     */
    dev = qdev_new(TYPE_RTL838X_SWITCH);
    /*
     * The switch's MAC address.  The real switch has its own in the U-Boot
     * environment, and so does a flash image that carries one.  Otherwise
     * it is a random, locally administered one, so that switches started
     * side by side differ, but it is fixed for the life of the QEMU process,
     * so that a reboot does not change it.
     */
    if (!flash_dinfo ||
        !rtl838x_flash_ethaddr(blk_by_legacy_dinfo(flash_dinfo), &mac)) {
        for (unsigned i = 0; i < 6; i++) {
            mac.a[i] = g_random_int_range(0, 256);
        }
        mac.a[0] = (mac.a[0] & 0xfc) | 0x02;
    }
    qdev_prop_set_macaddr(dev, "macaddr", mac.a);
    object_property_set_link(OBJECT(dev), "gpio", OBJECT(gpio), &error_abort);
    if (hpe) {
        qdev_prop_set_uint32(dev, "int-mode-ctrl", HPE_INT_MODE_CTRL);
    }
    if (hpe || netgear || senao) {
        qdev_prop_set_bit(dev, "flash-4byte", true);
    }
    if (rtl8332m) {
        qdev_prop_set_uint32(dev, "model-name-info", RTL838X_MODEL_RTL8332M);
        qdev_prop_set_uint32(dev, "chip-info", RTL838X_CHIP_INFO_RTL8332M);
        qdev_prop_set_bit(dev, "fe-phys", true);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, RTL838X_SW_BASE);
    /*
     * Older Realtek SDKs probe for an RTL8328 first, reading its chip ID at
     * 0xbb06fff8, past the end of this chip's switch window.  The hardware
     * answers with something that is not 0x8328 rather than a bus error.
     */
    create_unimplemented_device("rtl838x.switch-hole",
                                RTL838X_SW_BASE + RTL838X_SW_SIZE,
                                RTL838X_SW_HOLE_SIZE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(intc, RTL838X_IRQ_SWITCH));
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1,
                       qdev_get_gpio_in(intc, RTL838X_IRQ_ETH));

    /*
     * The eight front-panel ports the device tree labels lan1..lan8.  Each
     * claims the next unused -nic, so backends bind in command-line order; a
     * port that claims nothing has no cable in it and reports no carrier.
     */
    for (unsigned i = 0; i < RTL838X_SW_NUM_PORTS; i++) {
        DeviceState *port = qdev_new(TYPE_RTL838X_PORT);

        qdev_prop_set_uint8(port, "port", RTL838X_SW_PORT_FIRST + i);
        object_property_set_link(OBJECT(port), "switch", OBJECT(dev),
                                 &error_abort);
        qemu_configure_nic_device(port, true, NULL);
        qdev_realize_and_unref(port, NULL, &error_fatal);
    }

    /*
     * ns16550a, reg-shift 2, byte-wide registers, clocked from LXB.
     *
     * The endianness argument is counter-intuitive here.  The registers are
     * one byte wide at a four byte stride, so on this big-endian bus a 32-bit
     * read returns the register in the *top* lane -- which is what rt-loader
     * relies on when it polls the line status register for 0x20000000 rather
     * than 0x20.  DEVICE_LITTLE_ENDIAN is how that placement is spelled in
     * QEMU: it byte-swaps the 8-bit value the model returns into the high
     * byte of the word.  Byte accesses, which is what Linux uses given the
     * device tree's reg-io-width = <1>, are unaffected either way.
     */
    serial_mm_init(sysmem, RTL838X_UART0_BASE, 2,
                   qdev_get_gpio_in(intc, RTL838X_IRQ_UART0),
                   RTL838X_LXB_HZ / 16, serial_hd(0), DEVICE_LITTLE_ENDIAN);
    /*
     * The second UART is the one a Senao board's PoE controller hangs off;
     * its firmware polls the line-status register, which never settles with
     * no UART mapped there, so the board gets one even without a second
     * -serial: a null backend when the command line names none.
     */
    uart1 = serial_hd(1);
    if (!uart1 && senao) {
        uart1 = qemu_chr_new("rtl838x.uart1", "null", NULL);
    }
    if (uart1) {
        serial_mm_init(sysmem, RTL838X_UART1_BASE, 2,
                       qdev_get_gpio_in(intc, RTL838X_IRQ_UART1),
                       RTL838X_LXB_HZ / 16, uart1, DEVICE_LITTLE_ENDIAN);
    }

    if (machine->kernel_filename) {
        reset_info->vector = rtl838x_load_kernel(machine, kernel, kernel_len);
    } else if (own_bootloader) {
        /* Its bootloader loads the firmware, from the flash, every reset. */
        reset_info->bootloader = true;
    } else if (flash_dinfo) {
        reset_info->flash = blk_by_legacy_dinfo(flash_dinfo);
        /* Fail now rather than at the first reset, with no output. */
        rtl838x_load_flash(reset_info->flash, &error_fatal);
    } else {
        error_report("nothing to boot: give a kernel image with -kernel, or "
                     "a flash image with -drive if=mtd,format=raw,file=...");
        exit(1);
    }
}

static char *rtl838x_get_flash_model(Object *obj, Error **errp)
{
    const char *model = RTL838X_MACHINE(obj)->flash_model;

    return g_strdup(model ? model : RTL838X_FLASH_TYPE);
}

static void rtl838x_set_flash_model(Object *obj, const char *value,
                                    Error **errp)
{
    RTL838xMachineState *rms = RTL838X_MACHINE(obj);

    g_free(rms->flash_model);
    rms->flash_model = g_strdup(value);
}

static bool rtl838x_get_rtl8332m(Object *obj, Error **errp)
{
    return RTL838X_MACHINE(obj)->rtl8332m;
}

static void rtl838x_set_rtl8332m(Object *obj, bool value, Error **errp)
{
    RTL838X_MACHINE(obj)->rtl8332m = value;
}

static void rtl838x_machine_instance_init(Object *obj)
{
    RTL838xMachineState *rms = RTL838X_MACHINE(obj);

    rms->ext_wdt_ms = RTL838X_GPIO_RTL8332M_WDT_MS;
    object_property_add_uint32_ptr(obj, "ext-watchdog-ms", &rms->ext_wdt_ms,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "ext-watchdog-ms",
        "with rtl8332m=on, how long the external watchdog on GPIO A1 waits "
        "for a kick before it resets the machine; 0 for none (default "
        stringify(RTL838X_GPIO_RTL8332M_WDT_MS) ")");
}

static void rtl838x_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    /*
     * The RTL8332M FE switch for a firmware that does not say so itself, as
     * OpenWrt's for it does not: an RTL8332M with Fast Ethernet PHYs, an
     * RTL8231, its reset button, the JTAG pins of its GPIO lines and its
     * external watchdog.  Its flash dump needs no telling.
     */
    object_class_property_add_bool(oc, "rtl8332m", rtl838x_get_rtl8332m,
                                   rtl838x_set_rtl8332m);
    object_class_property_set_description(oc, "rtl8332m",
        "be the RTL8332M FE switch, whatever the firmware (default off)");

    /*
     * Which chip the 16 MiB flash identifies as.  The two firmwares disagree:
     * a current kernel needs SFDP tables from a chip with the real one's
     * JEDEC ID, which QEMU's model of it lacks, hence the default; the vendor
     * kernel knows nothing but the real ID, c2 20 18, "mx25l12805d" here.
     * An HPE 1920 and a Netgear GS108Tv3 have a 32 MiB chip instead, the
     * default when the firmware is theirs.
     */
    object_class_property_add_str(oc, "flash-model", rtl838x_get_flash_model,
                                  rtl838x_set_flash_model);
    object_class_property_set_description(oc, "flash-model",
        "m25p80 model of the SPI-NOR flash (default " RTL838X_FLASH_TYPE
        ", " RTL838X_FLASH_TYPE_32M " for HPE's and Netgear's firmware)");

    mc->desc = "Realtek RTL8380M switch SoC";
    mc->init = rtl838x_init;
    /* 4KEc plus MIPS16e; see patches/rtl838x.patch for why that matters. */
    mc->default_cpu_type = MIPS_CPU_TYPE_NAME("rtl8380");
    /*
     * QEMU adds a default NIC when the command line asks for no networking at
     * all, and lan1 claims it, so a bare boot comes up with user networking on
     * the first port.  Naming the model here is what makes that deliberate
     * rather than incidental; "-nic none" gives a switch with nothing plugged
     * into it.
     */
    mc->default_nic = TYPE_RTL838X_PORT;
    mc->default_ram_id = "rtl838x.ram";
    mc->default_ram_size = 128 * MiB;
    mc->max_cpus = 1;
}

static const TypeInfo rtl838x_machine_types[] = {
    {
        .name          = TYPE_RTL838X_MACHINE,
        .parent        = TYPE_MACHINE,
        .instance_size = sizeof(RTL838xMachineState),
        .instance_init = rtl838x_machine_instance_init,
        .class_init    = rtl838x_machine_class_init,
    },
};

DEFINE_TYPES(rtl838x_machine_types)
