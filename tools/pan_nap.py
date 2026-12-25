#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0+
"""Bluetooth PAN access point (NAP) for the i-mode adaptor emulation, Linux with BlueZ.

BlueRetro (CONFIG_BLUERETRO_IMODE) connects to this computer as a PANU, after it was paired once. This script
  - creates the bridge pan0 with the address 10.42.42.1/24 (--address),
  - runs dnsmasq on it as DHCP (and DNS) server,
  - registers the NAP service with BlueZ on pan0,
  - accepts pairing and service requests without asking (NoInputNoOutput agent),
  - optionally shares the internet connection (--nat),
  - with --pair, finds "i-Mode adapter" and pairs with it.

Pairing is needed once: run with --pair, or pair "i-Mode adapter" in the Bluetooth settings while this script runs.
BlueRetro stores this computer then and connects to it after every start. Pairing another computer replaces it.

The adapter sends redirected requests to the gateway (this computer) on port 8080, so run the game's server there,
listening on 0.0.0.0:8080 (or at least on the bridge address).

Needs root (bridge, dnsmasq, iptables) and the packages bluez, dnsmasq, python3-dbus, python3-gi.

    sudo tools/pan_nap.py [--pair [ADDRESS]] [--nat] [--address 10.42.42.1/24] [--bridge pan0]
"""

import argparse
import ipaddress
import signal
import subprocess
import sys

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

BUS_NAME = "org.bluez"
AGENT_PATH = "/blueretro/pan_agent"
DEVICE_NAME = "i-Mode adapter"
PAIR_TIMEOUT_S = 60


class Agent(dbus.service.Object):
    """Accepts everything: the adapter has no display and pairs with Just Works."""

    @dbus.service.method("org.bluez.Agent1", in_signature="", out_signature="")
    def Release(self):
        pass

    @dbus.service.method("org.bluez.Agent1", in_signature="os", out_signature="")
    def AuthorizeService(self, device, uuid):
        print(f"Authorizing {uuid} for {device}")

    @dbus.service.method("org.bluez.Agent1", in_signature="o", out_signature="")
    def RequestAuthorization(self, device):
        print(f"Pairing with {device}")
        self.trust(device)

    @dbus.service.method("org.bluez.Agent1", in_signature="ou", out_signature="")
    def RequestConfirmation(self, device, passkey):
        print(f"Pairing with {device}")
        self.trust(device)

    @dbus.service.method("org.bluez.Agent1", in_signature="o", out_signature="s")
    def RequestPinCode(self, device):
        return "0000"

    @dbus.service.method("org.bluez.Agent1", in_signature="", out_signature="")
    def Cancel(self):
        pass

    def trust(self, device):
        props = dbus.Interface(self.connection.get_object(BUS_NAME, device), "org.freedesktop.DBus.Properties")
        props.Set("org.bluez.Device1", "Trusted", dbus.Boolean(True))


def run(cmd, check=True):
    print("+", " ".join(cmd))
    return subprocess.run(cmd, check=check)


def find_adapter(bus):
    manager = dbus.Interface(bus.get_object(BUS_NAME, "/"), "org.freedesktop.DBus.ObjectManager")
    for path, interfaces in manager.GetManagedObjects().items():
        if "org.bluez.NetworkServer1" in interfaces:
            return path, interfaces["org.bluez.Adapter1"]["Address"]
    sys.exit("No Bluetooth adapter with the network server interface (is bluetoothd running?)")


class Pairing:
    """Discovers the adapter by its name and pairs with it."""

    def __init__(self, bus, adapter_path, address=None):
        self.address = address.upper() if address else None
        self.bus = bus
        self.adapter = dbus.Interface(bus.get_object(BUS_NAME, adapter_path), "org.bluez.Adapter1")
        self.adapter_path = adapter_path
        self.elapsed = 0
        self.busy = False

    def start(self):
        print(f'Searching for "{DEVICE_NAME}"...')
        try:
            self.adapter.StartDiscovery()
        except dbus.DBusException as e:
            print(f"Discovery: {e.get_dbus_message()}")
        GLib.timeout_add_seconds(1, self.poll)

    def find(self):
        manager = dbus.Interface(self.bus.get_object(BUS_NAME, "/"), "org.freedesktop.DBus.ObjectManager")
        for path, interfaces in manager.GetManagedObjects().items():
            device = interfaces.get("org.bluez.Device1")
            if not device or not path.startswith(self.adapter_path + "/"):
                continue
            if (device.get("Address") == self.address) if self.address else (device.get("Name") == DEVICE_NAME):
                return path, device
        return None, None

    def stop_discovery(self):
        try:
            self.adapter.StopDiscovery()
        except dbus.DBusException:
            pass

    def poll(self):
        if self.busy:
            return False
        self.elapsed += 1
        path, device = self.find()
        if path:
            self.stop_discovery()
            if device.get("Paired"):
                print(f"{device['Address']} is already paired. To pair again, remove it first: bluetoothctl remove {device['Address']}")
                return False
            print(f"Pairing with {device['Address']}...")
            self.busy = True
            dbus.Interface(self.bus.get_object(BUS_NAME, path), "org.bluez.Device1").Pair(
                reply_handler=lambda: self.paired(path, device["Address"]),
                error_handler=lambda e: print(f"Pairing failed: {e.get_dbus_message()}"),
                timeout=PAIR_TIMEOUT_S)
            return False
        if self.elapsed >= PAIR_TIMEOUT_S:
            self.stop_discovery()
            print(f'"{DEVICE_NAME}" not found. Is BlueRetro running the i-mode firmware?')
            return False
        return True

    def paired(self, path, address):
        props = dbus.Interface(self.bus.get_object(BUS_NAME, path), "org.freedesktop.DBus.Properties")
        props.Set("org.bluez.Device1", "Trusted", dbus.Boolean(True))
        print(f"Paired with {address}. It connects to this computer now and after every start.")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--bridge", default="pan0")
    parser.add_argument("--address", default="10.42.42.1/24", help="address of this computer on the bridge")
    parser.add_argument("--nat", action="store_true", help="share the internet connection of this computer")
    parser.add_argument("--pair", nargs="?", const="", metavar="ADDRESS",
                        help=f'find "{DEVICE_NAME}" (or the device with this address) and pair with it')
    args = parser.parse_args()

    interface = ipaddress.ip_interface(args.address)
    hosts = list(interface.network.hosts())
    dhcp_range = f"{hosts[9]},{hosts[49]},12h"

    run(["ip", "link", "add", args.bridge, "type", "bridge"], check=False)
    run(["ip", "addr", "replace", args.address, "dev", args.bridge])
    run(["ip", "link", "set", args.bridge, "up"])
    dnsmasq = subprocess.Popen(["dnsmasq", "--keep-in-foreground", "--bind-interfaces", f"--interface={args.bridge}",
                                "--except-interface=lo", f"--dhcp-range={dhcp_range}", "--log-dhcp"])
    if args.nat:
        run(["sysctl", "-q", "net.ipv4.ip_forward=1"])
        run(["iptables", "-t", "nat", "-A", "POSTROUTING", "-s", str(interface.network), "-j", "MASQUERADE"])

    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SystemBus()
    adapter_path, address = find_adapter(bus)
    adapter = bus.get_object(BUS_NAME, adapter_path)
    dbus.Interface(adapter, "org.freedesktop.DBus.Properties").Set("org.bluez.Adapter1", "Powered", dbus.Boolean(True))

    agent = Agent(bus, AGENT_PATH)
    agent_manager = dbus.Interface(bus.get_object(BUS_NAME, "/org/bluez"), "org.bluez.AgentManager1")
    agent_manager.RegisterAgent(AGENT_PATH, "NoInputNoOutput")
    agent_manager.RequestDefaultAgent(AGENT_PATH)

    server = dbus.Interface(adapter, "org.bluez.NetworkServer1")
    server.Register("nap", args.bridge)
    print(f"NAP ready on {address} ({args.bridge}, {interface}).")
    if args.pair is not None:
        Pairing(bus, adapter_path, args.pair or None).start()
    else:
        print(f'Not paired yet? Run with --pair, or pair "{DEVICE_NAME}" in the Bluetooth settings.')

    loop = GLib.MainLoop()
    signal.signal(signal.SIGINT, lambda *_: loop.quit())
    signal.signal(signal.SIGTERM, lambda *_: loop.quit())
    try:
        loop.run()
    finally:
        try:
            server.Unregister("nap")
            agent_manager.UnregisterAgent(AGENT_PATH)
        except dbus.DBusException:
            pass
        dnsmasq.terminate()
        if args.nat:
            run(["iptables", "-t", "nat", "-D", "POSTROUTING", "-s", str(interface.network), "-j", "MASQUERADE"],
                check=False)
        run(["ip", "link", "del", args.bridge], check=False)


if __name__ == "__main__":
    main()
