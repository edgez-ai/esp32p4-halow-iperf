"""Check ESP Security 1 with optional HaLow scanning and interactive provisioning."""
import argparse
import asyncio
import json
import os
from pathlib import Path
import sys

from bleak import BleakClient, BleakScanner

ROOT = Path(__file__).resolve().parents[1]
IDF = Path(os.environ.get("IDF_PATH", Path.home() / ".platformio/packages/framework-espidf"))
os.environ["IDF_PATH"] = str(IDF)
sys.path.insert(0, str(IDF / "tools/esp_prov"))
from security.security1 import Security1
import proto


async def main(args):
    config = (ROOT / "sdkconfig").read_text().splitlines()
    if args.ssid:
        from getpass import getpass
        ssid = args.ssid
        password = getpass("HaLow passphrase: ")
    pop = next(json.loads(line.split("=", 1)[1]) for line in config
               if line.startswith("CONFIG_BENCH_POP="))
    device = await BleakScanner.find_device_by_name(args.name, timeout=15)
    if not device:
        raise RuntimeError("No matching BLE advertisement")
    print("Connecting to", args.name, flush=True)
    async with BleakClient(device, timeout=20) as client:
        endpoints = {}
        for service in client.services:
            for characteristic in service.characteristics:
                for descriptor in characteristic.descriptors:
                    if descriptor.uuid.lower() == "00002901-0000-1000-8000-00805f9b34fb":
                        name = bytes(await client.read_gatt_descriptor(descriptor.handle)).decode().rstrip("\0")
                        if name in ["prov-session", "prov-config", "prov-scan", "proto-ver", "mqtt-config"]:
                            endpoints[name] = characteristic
        if not {"prov-session", "prov-config", "prov-scan", "proto-ver"}.issubset(endpoints):
            raise RuntimeError("Expected all four standard endpoint descriptors")
        await client.write_gatt_char(endpoints["proto-ver"], b"---", response=True)
        version = json.loads(bytes(await client.read_gatt_char(endpoints["proto-ver"])))
        if version["prov"]["sec_ver"] != 1:
            raise RuntimeError("Device does not advertise Security 1")
        security = Security1(pop, False)
        request = security.security1_session(None)
        while request is not None:
            await client.write_gatt_char(endpoints["prov-session"], request.encode("latin-1"), response=True)
            response = bytes(await client.read_gatt_char(endpoints["prov-session"]))
            request = security.security1_session(response.decode("latin-1"))
        print("Security 1 mutual proof verified", flush=True)
        async def exchange(endpoint, request, response_type):
            data = security.encrypt_data(request.SerializeToString())
            try:
                await client.write_gatt_char(endpoints[endpoint], data, response=True)
            except Exception as error:
                raise RuntimeError(f"{endpoint} write: {error}") from error
            try:
                data = bytes(await client.read_gatt_char(endpoints[endpoint]))
            except Exception as error:
                raise RuntimeError(f"{endpoint} read: {error}") from error
            result = response_type()
            result.ParseFromString(security.decrypt_data(data))
            return result

        if args.scan:
            pb = proto.wifi_scan_pb2
            request = pb.WiFiScanPayload(); request.cmd_scan_start.blocking = True
            result = await exchange("prov-scan", request, pb.WiFiScanPayload)
            if result.status:
                raise RuntimeError(f"Device scan failed: status {result.status}")
            request = pb.WiFiScanPayload(msg=2); request.cmd_scan_status.SetInParent()
            result = await exchange("prov-scan", request, pb.WiFiScanPayload)
            print("Scan finished:", result.resp_scan_status.scan_finished,
                  "AP count:", result.resp_scan_status.result_count, flush=True)

        if not args.ssid:
            return
        pb = proto.wifi_config_pb2
        request = pb.WiFiConfigPayload(msg=2)
        request.cmd_set_config.ssid = ssid.encode()
        request.cmd_set_config.passphrase = password.encode()
        result = await exchange("prov-config", request, pb.WiFiConfigPayload)
        if result.msg != 3 or result.resp_set_config.status:
            raise RuntimeError("Device rejected the network configuration")
        request = pb.WiFiConfigPayload(msg=4); request.cmd_apply_config.SetInParent()
        result = await exchange("prov-config", request, pb.WiFiConfigPayload)
        if result.msg != 5 or result.resp_apply_config.status:
            raise RuntimeError("Device could not apply the network configuration")
        for _ in range(70):
            await asyncio.sleep(1)
            request = pb.WiFiConfigPayload(); request.cmd_get_status.SetInParent()
            result = await exchange("prov-config", request, pb.WiFiConfigPayload)
            state = result.resp_get_status.sta_state
            if state == 0:
                print("HaLow IPv4 address", result.resp_get_status.connected.ip4_addr, flush=True)
                return
            if state == 3:
                raise RuntimeError("Device reported connection/persistence failure")
        raise RuntimeError("Timed out waiting for network connection")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("name", help="Exact PROV_ name")
    parser.add_argument("--scan", action="store_true", help="Also request a station scan")
    parser.add_argument("--ssid", help="Provision this SSID and prompt for its passphrase")
    asyncio.run(main(parser.parse_args()))
