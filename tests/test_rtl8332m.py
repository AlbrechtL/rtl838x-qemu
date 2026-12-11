#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Boot a full flash dump of an RTL8332M FE switch and check it.

The switch's firmware is no operating system but a bare-metal program built
on Realtek's SDK, shipped as a U-Boot standalone application that keeps
calling back into the preloader and U-Boot below it.  So the machine starts
at the reset vector and runs the dump's own preloader and U-Boot, which load
the firmware as they do on the switch.  The dump is used as it is, through
"snapshot=on", so nothing is ever written back to it.

Everything after that goes through the firmware's CLI on the serial console
and through the front-panel ports, eight 10/100 ones.  Run it through
"./rtl838x.sh test-stock <flash dump>", which recognises the dump and
supplies the container.
"""

import argparse
import os
import re
import socket
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "scripts"))

from test_boot import Console, Wire, arp, check, is_arp_reply  # noqa: E402
from test_stock import free_port, http_get, send  # noqa: E402
from test_netgear import icmp_echo, is_echo_reply, power_cycle  # noqa: E402

PROMPT = r"switch#"
MORE = r"---- More \(q/Q to quit\) ----"
# The factory account.
USER, PASSWORD = "admin", "admin"

SWITCH_IP = "192.168.10.1"      # the firmware's factory default
HOST_IP = "192.168.10.66"       # QEMU's user network, as seen from the switch
# What the configuration is changed to and has to survive a power cycle.
NEW_GATEWAY = "192.168.10.66"


def cli(con, cmd, timeout=60):
    """Run a command, paging through its output."""
    send(con, cmd)
    out = ""
    while True:
        m = con.expect(PROMPT + "|" + MORE, timeout)
        out += m.string[:m.start()]
        if m.group() != "---- More (q/Q to quit) ----":
            return out.replace("\r", "")
        con.proc.stdin.write(b" ")
        con.proc.stdin.flush()


def login(con, timeout):
    con.expect(r"Command Line Interface\s+Username: ", timeout)
    send(con, USER)
    con.expect(r"Password: ", 60)
    send(con, PASSWORD)
    con.expect(r"switch>", 60)
    send(con, "enable")
    con.expect(PROMPT, 60)


def port_status(con):
    """Each port's link and speed/duplex, from "show interface status"."""
    out = cli(con, "show interface status")
    return {int(p): (link, speed) for p, link, speed in
            re.findall(r"^P(\d)\s+\S+\s+(Up|Down)\s+\S+\s+(\S+)", out, re.M)}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", required=True)
    ap.add_argument("--qemu", default="qemu-system-mips")
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()
    return run(args)


def run(args):
    # lan1 and lan2 are cables this test holds the other end of, lan3 is
    # QEMU's user network, renumbered into the switch's factory subnet and
    # forwarding a local port to its web server.  lan4 to lan8 stay empty.
    # No -no-reboot: the test power-cycles the switch through the monitor.
    wires = [Wire(), Wire()]
    web = free_port()
    monitor = free_port()
    argv = [args.qemu, "-M", "rtl838x", "-m", "128", "-nographic",
            "-drive", "if=mtd,format=raw,file=%s,snapshot=on" % args.image,
            "-monitor", "tcp:127.0.0.1:%d,server=on,wait=off" % monitor]
    for w in wires:
        argv += ["-nic", w.nic_arg]
    argv += ["-nic", "user,model=rtl838x-port,net=192.168.10.0/24,host=%s,"
                     "hostfwd=tcp:127.0.0.1:%d-%s:80"
             % (HOST_IP, web, SWITCH_IP)]
    print("booting: %s" % " ".join(argv))

    con = Console(argv, args.verbose)
    failures = []
    try:
        for w in wires:
            w.accept()

        tests = []

        # The bootloader, from the reset vector.  The preloader says
        # nothing: its console is off in its own parameters, as on the
        # switch.
        m = con.expect(r"DRAM: +(\d+) MB\s+SPI-F: +1x(\d+) MB", 60)
        print("%-40s PASS" % "the preloader starts U-Boot")
        tests.append(check("U-Boot finds 128 MB and a 16 MB flash",
                           m.groups() == ("128", "16"), m.group()))
        m = con.expect(r"Booting image from partition \.\.\. (\d+)", 60)
        tests.append(check("U-Boot boots the first image slot",
                           m.group(1) == "0", m.group()))
        m = con.expect(r"Image Type: +([^\r\n]*)\r?\n", 60)
        tests.append(check("it is a standalone program",
                           "Standalone Program" in m.group(1), m.group()))
        m = con.expect(r"Chip (\w+) \((found|.*)\)", 120)
        tests.append(check("the SDK finds an RTL8332",
                           m.groups() == ("8332", "found"), m.group()))

        login(con, args.timeout)
        print("%-40s PASS" % "logs in with the factory account")
        stages = re.findall(r"\$\$\$ ([\w ]+)\.\.\.(\S+)", con.log)
        tests.append(check("every start-up stage reports O.K",
                           len(stages) == 4 and
                           all(r.startswith("O.K") for _, r in stages),
                           str(stages)))

        ip = cli(con, "show ip")
        tests.append(check("the address is the factory one",
                           "Address ip:%s" % SWITCH_IP in ip, ip.strip()))

        # The firmware polls its PHYs for link changes.
        status = {}
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            status = port_status(con)
            if all(status.get(p, ("",))[0] == "Up" for p in (1, 2, 3)):
                break
            time.sleep(3)
        tests.append(check("the three cabled ports are up at 100 Mb/s",
                           all(status.get(p) == ("Up", "100/FULL")
                               for p in (1, 2, 3)), str(status)))
        tests.append(check("the uncabled ports are down",
                           all(status.get(p, ("",))[0] == "Down"
                               for p in range(4, 9)), str(status)))

        # From outside, as in test_boot.py.
        station_a = b"\x52\x54\x00\xaa\xbb\xcc"
        station_b = b"\x52\x54\x00\xdd\xee\xff"

        wires[0].send(arp(station_a, "192.168.10.100", SWITCH_IP))
        reply = wires[0].recv(is_arp_reply)
        tests.append(check("the switch answers an arp for its address",
                           reply is not None, "no reply on port 1"))
        if reply:
            wires[0].send(icmp_echo(station_a, reply[6:12], "192.168.10.100",
                                    SWITCH_IP))
        tests.append(check("the switch answers a ping on port 1",
                           reply is not None and
                           wires[0].recv(is_echo_reply) is not None,
                           "no echo reply on port 1"))

        wires[1].send(arp(station_b, "192.168.10.200", "192.168.10.201"))
        time.sleep(1)
        probe = station_b + station_a + b"\x88\xb5" + b"switchtest"
        wires[0].send(probe)
        is_probe = lambda f: f[12:14] == b"\x88\xb5"
        tests.append(check("port 1 to port 2 is switched in hardware",
                           wires[1].recv(is_probe) is not None,
                           "nothing arrived on port 2"))
        tests.append(check("a frame is not reflected to its source",
                           wires[0].recv(is_probe, timeout=2) is None,
                           "port 1 saw its own frame"))

        page = http_get(web, timeout=60)
        tests.append(check("the web interface answers",
                           re.match(r"HTTP/1\.\d \d\d\d", page) is not None,
                           page[:200]))

        # "write memory" saves the configuration to the flash, through the
        # flash driver U-Boot left in the preloader's function table.  Only
        # a flash that kept it shows it after a power cycle.
        send(con, "configure")
        con.expect(r"switch\(config\)#", 60)
        send(con, "ip address %s 255.255.255.0 %s" % (SWITCH_IP, NEW_GATEWAY))
        con.expect(r"switch\(config\)#", 120)
        send(con, "exit")
        con.expect(PROMPT, 60)
        saved = cli(con, "write memory", timeout=120)
        tests.append(check("the configuration is saved to flash",
                           "Update Complete" in saved, saved.strip()))
        power_cycle(monitor)
        login(con, args.timeout)
        ip = cli(con, "show ip")
        tests.append(check("the configuration survives a power cycle",
                           "Address gateway:%s" % NEW_GATEWAY in ip,
                           ip.strip()))

        # What the SDK and the firmware print when the board is not what
        # they expect.
        complaints = re.findall(r"[^\n]*(?:RT_ERR|rtkErr|ERROR|[Ff]ail)"
                                r"[^\n]*", con.log)
        tests.append(check("no SDK errors or failures",
                           not complaints, "\n".join(complaints[:10])))

        failures = [t for t in tests if not t]
    except (TimeoutError, RuntimeError) as e:
        print("FAIL: %s" % e)
        failures = [False]
    finally:
        for w in wires:
            w.close()
        con.close()

    print()
    if failures:
        print("%d check(s) failed" % len(failures))
        return 1
    print("all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
