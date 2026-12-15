"""Host-side BLE terminal scan/connect smoke test (requires bleak).

Connects to the TinyGate provisioning peripheral, subscribes to status
notifications, asks the gateway to scan compatible terminals, prints the
devices, then asks the gateway to connect to one device and waits for the
link-state notification. No Wi-Fi credentials or secrets are used.
"""
import argparse
import asyncio
import sys

from bleak import BleakClient, BleakScanner

STATUS_CHAR = "6f1a0003-7d3c-4c1e-9a7f-74696e796761"
TERMINAL_CHAR = "6f1a0004-7d3c-4c1e-9a7f-74696e796761"


async def find_gateway(name: str | None):
    found = await BleakScanner.discover(timeout=8, return_adv=True)
    for device, _adv in found.values():
        device_name = device.name or ""
        if name is not None:
            if device_name == name:
                return device
        elif device_name.startswith("TinyGate-") and not device_name.startswith(
            ("TinyGate-LED-", "TinyGate-Sensor-")
        ):
            return device
    return None


async def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--name", default=None, help="gateway BLE name, e.g. TinyGate-fe0b")
    parser.add_argument("--address", default=None, help="terminal address to connect")
    parser.add_argument("--scan-seconds", type=float, default=4.5)
    parser.add_argument(
        "--brightness",
        type=int,
        default=None,
        help="optional 0..100 brightness command after connecting a controller",
    )
    args = parser.parse_args()
    if args.brightness is not None and not 0 <= args.brightness <= 100:
        parser.error("--brightness must be 0..100")

    gateway = await find_gateway(args.name)
    if gateway is None:
        print("no TinyGate gateway peripheral found")
        return 1
    print("gateway", gateway.name, gateway.address, flush=True)

    notes: list[str] = []
    devices: list[dict] = []
    connected = asyncio.Event()
    brightness_applied = asyncio.Event()
    target_address: list[str | None] = [None]

    def on_notify(_sender, data: bytearray) -> None:
        text = bytes(data).decode(errors="replace")
        notes.append(text)
        print("notify:", text, flush=True)
        try:
            import json

            message = json.loads(text)
        except ValueError:
            return
        if message.get("state") == "scan_device":
            devices.append(message)
        if (
            message.get("state") == "terminal"
            and message.get("result") == "connected"
            and (args.address is None or message.get("address") == args.address)
        ):
            target_address[0] = message.get("address")
            connected.set()
        if (
            message.get("state") == "brightness"
            and message.get("result") == "applied"
            and message.get("address") == target_address[0]
            and message.get("value") == args.brightness
        ):
            brightness_applied.set()

    async with BleakClient(gateway, timeout=10) as client:
        await client.start_notify(STATUS_CHAR, on_notify)
        await asyncio.sleep(0.3)
        await client.write_gatt_char(TERMINAL_CHAR, b"scan", response=True)
        print("wrote scan", flush=True)
        await asyncio.sleep(args.scan_seconds)
        if not devices:
            print("no compatible devices found")
            return 1

        target = None
        for device in devices:
            if args.address and device.get("address") == args.address:
                target = device
                break
        if target is None:
            target = next(
                (d for d in devices if d.get("role") == "controller"), devices[0]
            )
        command = f"{target['role']} {target['address']} {target['type']}"
        print("connecting:", command, flush=True)
        await client.write_gatt_char(
            TERMINAL_CHAR, command.encode(), response=True
        )
        try:
            await asyncio.wait_for(connected.wait(), timeout=12)
        except asyncio.TimeoutError:
            print("no connected notification")
            return 1
        if args.brightness is not None:
            if target.get("role") != "controller":
                print("selected device is not a controller")
                return 1
            command = f"brightness {target['address']} {args.brightness}"
            print("brightness:", command, flush=True)
            await client.write_gatt_char(
                TERMINAL_CHAR, command.encode(), response=True
            )
            try:
                await asyncio.wait_for(brightness_applied.wait(), timeout=10)
            except asyncio.TimeoutError:
                print("no brightness applied notification")
                return 1
        await asyncio.sleep(0.3)
    print("done")
    return 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
