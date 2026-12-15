"""Host-side BLE provisioning smoke test (requires `pip install bleak`).

Scans for the TinyGate provisioning peripheral, subscribes to status
notifications, writes Wi-Fi credentials and a terminal binding command, and
prints everything it sees.
"""
import asyncio
import sys

from bleak import BleakClient, BleakScanner

SERVICE = "6f1a0001-7d3c-4c1e-9a7f-74696e796761"
WIFI_CHAR = "6f1a0002-7d3c-4c1e-9a7f-74696e796761"
STATUS_CHAR = "6f1a0003-7d3c-4c1e-9a7f-74696e796761"
TERMINAL_CHAR = "6f1a0004-7d3c-4c1e-9a7f-74696e796761"


async def main() -> int:
    ssid = sys.argv[1] if len(sys.argv) > 1 else "TestSSID"
    password = sys.argv[2] if len(sys.argv) > 2 else "password123"
    print("scanning for TinyGate provisioning peripheral...", flush=True)
    found = await BleakScanner.discover(timeout=10, return_adv=True)
    target = None
    for device, _adv in found.values():
        if device.name and device.name.startswith("TinyGate"):
            target = device
            break
    if target is None:
        print("no TinyGate device found:", [(d.name, d.address) for d, _ in found.values()])
        return 1
    print(f"found {target.name} {target.address}", flush=True)

    async with BleakClient(target) as client:
        print("connected", client.is_connected, flush=True)
        for service in client.services:
            print("service", service.uuid, [c.uuid for c in service.characteristics])

        def on_notify(_sender, data: bytearray) -> None:
            print("notify:", data.decode(errors="replace"), flush=True)

        await client.start_notify(STATUS_CHAR, on_notify)
        await client.write_gatt_char(WIFI_CHAR, f"{ssid}\n{password}".encode(), response=False)
        print("wrote wifi credentials", flush=True)
        await asyncio.sleep(8.0)
        await client.write_gatt_char(TERMINAL_CHAR, b"controller aabbccddeeff public", response=False)
        print("wrote terminal binding", flush=True)
        await asyncio.sleep(2.0)
        await client.stop_notify(STATUS_CHAR)
    print("done", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
