#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Boot OpenWrt for the RTL8332M FE switch and check what is particular to it.

The image does not tell the machine which board it is for, so the machine is
told: "-M rtl838x,rtl8332m=on" makes it an RTL8332M with 10/100 PHYs, an
RTL8231 on the auxiliary MDIO bus, a reset button and a "reset-mac" line on
pins that are JTAG's until GMII_INTF_SEL says otherwise, and an external
watchdog on GPIO A1 that resets the machine unless it is toggled often
enough.  The flash is the board's layout, built here: U-Boot's environment
at 0xe0000 with a placeholder ethaddr, and the sysinfo block at 0xf0000 with
the MAC address OpenWrt has to use instead.

Two boots.  The initramfs image first, with -kernel, which is checked and
then installs the sysupgrade image into the flash; it is fetched over QEMU's
user network on lan2.  Then the flash on its own, the way the board's
U-Boot boots it, and once more after a reboot, to see the configuration
survive.

The front panel is reversed: lan1 is switch port 15, lan8 port 8.  The ports
claim -nic options from port 8 up, so the first -nic is lan8, and lan1 is
left without a cable.

Run it through "./rtl838x.sh test <initramfs image>", which recognises the
image by its device tree and passes it on here; the sysupgrade image is
looked for next to it.
"""

import functools
import http.server
import os
import re
import socket
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "scripts"))

import imgtool  # noqa: E402
from test_boot import (CONSOLE_BANNER, PROMPT, Console, Wire, arp,  # noqa: E402
                       check, is_arp_reply)
from test_stock import free_port  # noqa: E402

COMPATIBLE = b"albrecht,rtl8332m-fe-switch"

# The board's flash layout, from its device tree.
UBOOT_ENV = 0xe0000
SYSINFO = 0xf0000
ENV_ETHADDR = "00:E0:4C:00:00:01"           # Realtek's placeholder
SYSINFO_MAC = "021e94008332"                # what OpenWrt has to use
MAC = "02:1e:94:00:83:32"

GUEST_IP = "192.168.1.1"
HOST_IP = "192.168.1.2"     # QEMU's user network, as seen from the guest

# Switch registers the board's set-up writes, physical addresses.
GMII_INTF_SEL = 0x1b001000
LED_MODE_SEL = 0x1b001004
LED_GLB_CTRL = 0x1b00a000
LED_MODE_CTRL = 0x1b00a004
LED_P_EN_CTRL = 0x1b00a008

WDT_TIMEOUT_MS = 1300       # the machine's default for this board


def is_rtl8332m_image(path):
    """Whether this OpenWrt image's device tree is the RTL8332M FE switch's."""
    try:
        return COMPATIBLE in imgtool.load(path).dtb()
    except Exception:
        return False


def make_flash(path):
    flash = bytearray(b"\xff" * imgtool.FLASH_SIZE)
    flash[UBOOT_ENV:UBOOT_ENV + imgtool.FLASH_ENV_SIZE] = imgtool.uboot_env(
        {"ethaddr": ENV_ETHADDR, "bootcmd": "boota"})
    flash[SYSINFO:SYSINFO + imgtool.FLASH_ENV_SIZE] = imgtool.uboot_env(
        {"mac": SYSINFO_MAC, "sn": "QEMU8332"})
    with open(path, "wb") as f:
        f.write(flash)


class Monitor:
    """The human monitor, over TCP, one command at a time."""

    def __init__(self, port):
        self.port = port

    def cmd(self, line):
        with socket.create_connection(("127.0.0.1", self.port), timeout=10) as m:
            m.settimeout(1.0)
            m.sendall(line.encode() + b"\n")
            out = b""
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                try:
                    data = m.recv(65536)
                except socket.timeout:
                    if out.count(b"(qemu)") >= 2:
                        break
                    continue
                if not data:
                    break
                out += data
        text = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", out.decode(errors="replace"))
        # What follows the echoed command, up to the next prompt.
        reply = text.split(line, 1)[-1]
        return reply.split("(qemu)", 1)[0].strip()

    def word(self, addr):
        m = re.search(r"%x:\s+0x([0-9a-f]+)" % addr, self.cmd("xp /1wx 0x%x" % addr))
        return int(m.group(1), 16) if m else None

    def qom(self, prop):
        out = self.cmd("qom-get /machine/gpio %s" % prop)
        m = re.search(r"^(\d+)$", out, re.M)
        return int(m.group(1)) if m else None


def serve(directory):
    """An HTTP server for the sysupgrade image, on the container's loopback."""
    handler = functools.partial(http.server.SimpleHTTPRequestHandler,
                                directory=directory)
    handler.log_message = lambda *a: None
    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    return httpd


def login(con, timeout):
    con.expect(re.escape(CONSOLE_BANNER), timeout)
    con.send("")
    con.expect(r"[#$] ", timeout)
    con.send("export PS1='RTL'\"TEST> \"")
    con.expect(re.escape(PROMPT), timeout)
    # Kernel messages on the console would land in the middle of replies.
    con.run("dmesg -n 1", timeout)


def machine_args(args, monitor):
    return [args.qemu, "-M", "rtl838x,rtl8332m=on", "-m", "128",
            "-nographic", "-monitor",
            "tcp:127.0.0.1:%d,server=on,wait=off" % monitor]


def boot_timing(args, tests):
    """From reset to /init with a fixed instruction rate, for the watchdog.

    Without -icount, QEMU's virtual time is the host's, and the guest runs
    as fast as TCG can make it: whatever else the host does shows up as
    time the guest went without kicking the watchdog.  shift=1 is 500
    million instructions a second, which the kernel calibrates to 498.89
    BogoMIPS, as on the RTL838x at 500 MHz.  Only the boot is run like
    that: past /init, this machine stalls with -icount.
    """
    monitor = free_port()
    argv = machine_args(args, monitor) + [
        "-no-reboot", "-icount", "shift=%d" % args.icount,
        "-kernel", args.image, "-nic", "none"]
    print("booting: %s" % " ".join(argv))
    con = Console(argv, args.verbose)
    mon = Monitor(monitor)
    try:
        m = con.expect(r"Running on (RTL\w+) ", 120)
        m = con.expect(r"([\d.]+) BogoMIPS", 120)
        print("    %s BogoMIPS" % m.group(1))
        gap = boot_gap(con, mon)
        tests.append(check("rt-loader and the kernel kick in time",
                           gap is not None and gap < WDT_TIMEOUT_MS and
                           not watchdog_resets(con),
                           "longest gap %s ms" % gap))
    except (TimeoutError, RuntimeError) as e:
        tests.append(check("rt-loader and the kernel kick in time", False,
                           "%s" % e))
    finally:
        con.close()


def watchdog_resets(con):
    return re.findall(r"external watchdog on GPIO line \d+ was not kicked[^\n]*",
                      con.log)


def boot_gap(con, mon):
    """The longest the watchdog went unkicked from reset to /init."""
    con.expect(r"Run /\S*init as init process", 120)
    gap, at = mon.qom("wdt-max-gap-ms"), mon.qom("wdt-max-gap-at-ms")
    print("    watchdog, reset to /init: longest gap %s ms, ending %s ms "
          "after reset" % (gap, at))
    return gap


def check_watchdog(tests, con, mon, what):
    """It never fired, and is kicked.  How close it came is only reported:
    the real watchdog's timeout is not known, and QEMU's timing is not the
    board's."""
    resets = watchdog_resets(con)
    tests.append(check("%s: the watchdog never fired" % what, not resets,
                       "; ".join(resets)))
    gap, at = mon.qom("wdt-max-gap-ms"), mon.qom("wdt-max-gap-at-ms")
    kicks = mon.qom("wdt-kicks")
    print("    watchdog: %s kicks, longest gap %s ms, ending %s ms after reset"
          % (kicks, gap, at))
    for close in re.findall(r"external watchdog on GPIO line \d+ went[^\n]*",
                            con.log):
        print("    close call: %s" % close)
    tests.append(check("%s: the watchdog is kicked" % what,
                       kicks is not None and kicks > 10, "kicks: %s" % kicks))


def initramfs(args, flash, sysupgrade, tests):
    """Boot the initramfs image, check the board, install the sysupgrade."""
    monitor = free_port()
    httpd = serve(os.path.dirname(sysupgrade)) if sysupgrade else None
    # lan8 and lan7 are cables this test holds, lan6..lan3 go to a hub with
    # nothing else on it, lan2 is QEMU's user network in the guest's subnet,
    # and lan1 has nothing.
    wires = [Wire(), Wire()]
    argv = machine_args(args, monitor) + [
        "-no-reboot", "-kernel", args.image,
        "-drive", "if=mtd,format=raw,file=%s" % flash]
    for w in wires:
        argv += ["-nic", w.nic_arg]
    for hub in range(3, 7):
        argv += ["-nic", "hubport,hubid=%d,model=rtl838x-port" % hub]
    argv += ["-nic", "user,model=rtl838x-port,net=192.168.1.0/24,host=%s,"
                     "dhcpstart=192.168.1.100" % HOST_IP]
    print("booting: %s" % " ".join(argv))

    con = Console(argv, args.verbose)
    mon = Monitor(monitor)
    try:
        for w in wires:
            w.accept()
        m = con.expect(r"Running on (RTL\w+) ", 60)
        tests.append(check("rt-loader runs on an RTL8332M",
                           m.group(1) == "RTL8332M", m.group()))
        boot_gap(con, mon)
        login(con, args.timeout)
        print("%-40s PASS" % "reaches the console prompt")

        soc = con.run("dmesg | grep -m1 'Realtek RTL'")
        tests.append(check("the kernel finds an RTL8332M",
                           "RTL8332M" in soc, soc.strip()))
        board = con.run("cat /tmp/sysinfo/board_name").strip()
        tests.append(check("the board is albrecht,rtl8332m-fe-switch",
                           board == COMPATIBLE.decode(), board))

        mtd = con.run("cat /proc/mtd")
        names = re.findall(r'"([^"]+)"', mtd)
        tests.append(check("the flash has the board's partitions",
                           names[:6] == ["u-boot", "u-boot-env", "sysinfo",
                                         "jffs2_cfg", "jffs2_log", "firmware"],
                           " ".join(names)))

        # GPIOs: the watchdog and the JTAG pins on the SoC, the expander.
        con.run("mount -t debugfs none /sys/kernel/debug 2>/dev/null")
        gpio = con.run("cat /sys/kernel/debug/gpio")
        def line(label):
            m = re.search(r"\|%s\s*\)\s+(\w+)\s+(\w+)" % label, gpio)
            return m.groups() if m else None
        tests.append(check("the GPIO watchdog has its line",
                           line("watchdog") is not None and
                           line("watchdog")[0] == "out", gpio))
        tests.append(check("reset-mac is driven high",
                           line("reset-mac") == ("out", "hi"),
                           "reset-mac: %s" % (line("reset-mac"),)))
        tests.append(check("the reset button reads released",
                           line("reset") == ("in", "hi"),
                           "reset: %s" % (line("reset"),)))
        sel = mon.word(GMII_INTF_SEL)
        tests.append(check("JTAG_SEL gives the JTAG pins to GPIO",
                           sel is not None and (sel >> 2) & 3 == 2,
                           "GMII_INTF_SEL = %s" % (hex(sel) if sel is not None else sel)))
        tests.append(check("no failsafe mode",
                           "failsafe button" not in con.log and
                           "- failsafe -" not in con.log,
                           "the console says failsafe"))

        tests.append(check("the RTL8231 is there with 37 lines",
                           re.search(r"gpiochip\d+: 37 GPIOs, parent: mdio_bus/"
                                     r"realtek-aux-mdio:00", gpio) is not None,
                           gpio))
        tests.append(check("the power inputs read present",
                           line("pwr1") == ("in", "hi") and
                           line("pwr2") == ("in", "hi"),
                           "pwr1 %s, pwr2 %s" % (line("pwr1"), line("pwr2"))))
        leds = con.run("echo $(ls /sys/class/leds)").split()
        tests.append(check("the ring, fault and rm LEDs exist",
                           {"ring", "fault", "rm"} <= set(leds), " ".join(leds)))
        # Commands stay short: the console wraps at 80 columns, and the
        # wrapped echo would end up in the reply.
        con.run("cd /sys/kernel/debug/pinctrl/*rtl8231*")
        pins = con.run("grep -c 'device leds function led' pinmux-pins").strip()
        con.run("cd")
        tests.append(check("RTL8231 pins 0..21 are in LED mode",
                           pins == "22", "LED pins: %s" % pins))
        deferred = con.run("cat /sys/kernel/debug/devices_deferred").strip()
        tests.append(check("no device is left deferred", not deferred, deferred))

        # The port LEDs, as the stock firmware sets them up.
        regs = {name: mon.word(addr) for name, addr in (
            ("LED_MODE_SEL", LED_MODE_SEL), ("LED_GLB_CTRL", LED_GLB_CTRL),
            ("LED_MODE_CTRL", LED_MODE_CTRL), ("LED_P_EN_CTRL", LED_P_EN_CTRL))}
        shown = ", ".join("%s %s" % (k, hex(v) if v is not None else v)
                          for k, v in regs.items())
        tests.append(check("the port LEDs are serial, 2 a port",
                           regs["LED_MODE_SEL"] is not None and
                           regs["LED_MODE_SEL"] & 3 == 0 and
                           regs["LED_GLB_CTRL"] is not None and
                           regs["LED_GLB_CTRL"] & 0x3f == 0x1b, shown))
        tests.append(check("LED0 link/act, LED1 speed, LED2 off",
                           regs["LED_MODE_CTRL"] == 0x3e807d00, shown))
        tests.append(check("the LEDs of ports 8..15 are on",
                           regs["LED_P_EN_CTRL"] == 0xff00, shown))

        # The ports: eight 10/100 ones, the front panel reversed.
        ports = ["lan%d" % i for i in range(1, 9)]
        links = con.run("echo /sys/class/net/*")
        missing = [p for p in ports if not re.search(r"\b%s\b" % p, links)]
        tests.append(check("lan1..lan8 exist", not missing, "missing: %s" % missing))
        state = {}
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            out = con.run("grep . /sys/class/net/lan*/operstate")
            state = dict(re.findall(r"/(lan\d)/operstate:(\w+)", out))
            if [state.get(p) for p in ports[1:]].count("up") == 7:
                break
            con.run("sleep 5")
        tests.append(check("lan2..lan8 are up",
                           [state.get(p) for p in ports[1:]].count("up") == 7,
                           "%s" % state))
        tests.append(check("lan1 (switch port 15) has no cable",
                           state.get("lan1") not in (None, "up"),
                           "lan1: %s" % state.get("lan1")))
        mapping = [con.run("cat /sys/class/net/%s/phys_port_name" % p).strip()
                   for p in ("lan8", "lan1")]
        tests.append(check("lan8 is port 8, lan1 port 15",
                           mapping == ["p8", "p15"], "%s" % mapping))
        speed = con.run("cat /sys/class/net/lan[2-8]/speed").split()
        tests.append(check("the ports run at 100 Mb/s",
                           speed == ["100"] * 7, "speeds: %s" % speed))
        duplex = con.run("cat /sys/class/net/lan[2-8]/duplex").split()
        tests.append(check("full duplex", duplex == ["full"] * 7,
                           "duplex: %s" % duplex))
        modes = con.run("ethtool lan8")
        tests.append(check("lan8 supports no gigabit",
                           "100baseT/Full" in modes and "1000baseT" not in modes,
                           modes))
        # lan8's PHY, at SMI address 8; DSA ports have no phydev link.
        driver = con.run(
            "readlink /sys/bus/mdio_bus/devices/realtek-mdio-0:08/driver").strip()
        tests.append(check("lan8's PHY binds as the RTL8208L (internal)",
                           driver.endswith("Realtek RTL8208L (internal)"),
                           driver))
        modes = con.run("ethtool lan1")
        tests.append(check("lan1 advertises no gigabit",
                           "100baseT/Full" in modes and "1000baseT" not in modes,
                           modes))

        # The MAC address from sysinfo, not U-Boot's placeholder.
        addr = con.run("cat /sys/class/net/switch/address").strip()
        tests.append(check("the switch uses the sysinfo MAC", addr == MAC, addr))
        label = con.run("jsonfilter -i /etc/board.json -e @.system.label_macaddr").strip()
        tests.append(check("the label MAC is the sysinfo MAC", label == MAC, label))
        env = con.run("fw_printenv ethaddr").strip()
        tests.append(check("fw_printenv reads U-Boot's environment",
                           env == "ethaddr=" + ENV_ETHADDR, env))

        # Traffic: a station on lan8 asks the guest for its address, then
        # sends something to a station on lan7.
        station_a = b"\x52\x54\x00\xaa\xbb\xcc"
        station_b = b"\x52\x54\x00\xdd\xee\xff"
        wires[0].send(arp(station_a, "192.168.1.100", GUEST_IP))
        reply = wires[0].recv(is_arp_reply)
        tests.append(check("the guest answers an arp on lan8",
                           reply is not None, "no reply on lan8"))
        wires[1].send(arp(station_b, "192.168.1.200", "192.168.1.201"))
        con.run("sleep 1")
        wires[0].send(station_b + station_a + b"\x88\xb5" + b"switchtest")
        is_probe = lambda f: f[12:14] == b"\x88\xb5"
        tests.append(check("lan8 to lan7 is switched in hardware",
                           wires[1].recv(is_probe) is not None,
                           "nothing arrived on lan7"))

        bad = con.run("dmesg | grep -cE 'Unhandled|BUG:|Oops|WARNING:'").strip()
        tests.append(check("no kernel oops or warnings", bad.startswith("0"), bad))
        check_watchdog(tests, con, mon, "initramfs")

        if not sysupgrade:
            print("no sysupgrade image next to the initramfs one: skipping the "
                  "installation")
            return False
        name = os.path.basename(sysupgrade)
        con.run("wget -q -O /tmp/fw.bin http://%s:%d/%s; echo rc=$?"
                % (HOST_IP, httpd.server_address[1], name), 300)
        size = con.run("wc -c < /tmp/fw.bin").strip()
        tests.append(check("the sysupgrade image is fetched over lan2",
                           size == str(os.path.getsize(sysupgrade)),
                           "%s bytes" % size))
        test = con.run("sysupgrade -T /tmp/fw.bin; echo rc=$?", 120)
        tests.append(check("sysupgrade accepts the image",
                           "rc=0" in test, test.strip()))
        con.send("sysupgrade -n /tmp/fw.bin")
        con.expect(r"Upgrade completed", 600)
        print("%-40s PASS" % "sysupgrade writes the flash")
        # -no-reboot: the reboot that follows ends QEMU.
        deadline = time.monotonic() + 120
        while con.proc.poll() is None and time.monotonic() < deadline:
            time.sleep(1)
        tests.append(check("and reboots", con.proc.poll() is not None,
                           "QEMU is still running"))
        return True
    finally:
        for w in wires:
            w.close()
        con.close()
        if httpd:
            httpd.shutdown()


def boot_flash(args, flash):
    """Start the machine on the flash alone, as the board's U-Boot would.

    With -no-reboot: a reset nobody asked for ends QEMU, with the reason in
    the log, rather than starting a boot the test does not expect.
    """
    monitor = free_port()
    argv = machine_args(args, monitor) + [
        "-no-reboot", "-drive", "if=mtd,format=raw,file=%s" % flash,
        # Two cabled ports, each on a hub of its own: two ports of one
        # bridge on the same hub would be a loop, and the broadcast storm
        # runs in QEMU's main loop and freezes the machine.
        "-nic", "hubport,hubid=1,model=rtl838x-port",
        "-nic", "hubport,hubid=2,model=rtl838x-port"]
    print("booting: %s" % " ".join(argv))
    con = Console(argv, args.verbose)
    mon = Monitor(monitor)
    con.expect(r"Running on (RTL\w+) ", 60)
    boot_gap(con, mon)
    login(con, args.timeout)
    return con, mon


def reboot(con):
    """reboot, which -no-reboot turns into QEMU exiting."""
    con.send("reboot")
    deadline = time.monotonic() + 120
    while con.proc.poll() is None and time.monotonic() < deadline:
        try:
            con.expect(r"reboot: Restarting system", 1)
        except (TimeoutError, RuntimeError):
            pass
    return con.proc.poll() is not None and "Restarting system" in con.log


def from_flash(args, flash, tests):
    """Boot what sysupgrade installed, change something, reboot, look again."""
    con, mon = boot_flash(args, flash)
    try:
        print("%-40s PASS" % "the flash's uImage boots to a prompt")

        mtd = con.run("cat /proc/mtd")
        names = re.findall(r'"([^"]+)"', mtd)
        tests.append(check("firmware is split into kernel and rootfs",
                           {"kernel", "rootfs", "rootfs_data"} <= set(names),
                           " ".join(names)))
        deadline = time.monotonic() + 300
        mounts = ""
        while time.monotonic() < deadline:
            mounts = con.run("grep ' /overlay ' /proc/mounts")
            if "jffs2" in mounts:
                break
            con.run("sleep 5")
        tests.append(check("the overlay is JFFS2 on rootfs_data",
                           "jffs2" in mounts, mounts.strip()))
        addr = con.run("cat /sys/class/net/switch/address").strip()
        tests.append(check("the switch uses the sysinfo MAC", addr == MAC, addr))
        check_watchdog(tests, con, mon, "flash")

        con.run("uci set system.@system[0].hostname=rtl8332m-qemu")
        con.run("uci commit system; sync")
        tests.append(check("reboot restarts the machine", reboot(con),
                           "no restart"))
    finally:
        con.close()

    con, mon = boot_flash(args, flash)
    try:
        print("%-40s PASS" % "and boots from the flash again")
        host = con.run("uci get system.@system[0].hostname").strip()
        tests.append(check("the configuration survives a reboot",
                           host == "rtl8332m-qemu", host))
        check_watchdog(tests, con, mon, "after the reboot")
    finally:
        con.close()


def run(args):
    sysupgrade = args.image.replace("-initramfs-kernel.bin",
                                    "-squashfs-sysupgrade.bin")
    if sysupgrade == args.image or not os.path.exists(sysupgrade):
        sysupgrade = None
    tests = []
    with tempfile.TemporaryDirectory(prefix="rtl8332m-") as tmp:
        flash = os.path.join(tmp, "flash.bin")
        make_flash(flash)
        if args.icount is None:
            args.icount = 1
        boot_timing(args, tests)
        try:
            if initramfs(args, flash, sysupgrade, tests):
                from_flash(args, flash, tests)
        except (TimeoutError, RuntimeError) as e:
            print("FAIL: %s" % e)
            tests.append(False)

    print()
    failures = [t for t in tests if not t]
    if failures:
        print("%d check(s) failed" % len(failures))
        return 1
    print("all checks passed")
    return 0
