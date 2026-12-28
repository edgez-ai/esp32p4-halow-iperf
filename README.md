# ESP32-P4 HaLow iPerf receiver

EdgeZ P4/C6 board with a USB FGH200M (MM8108) radio. The ESP32-C6 runs ESP-Hosted over SDIO for BLE. The P4 handles provisioning, the Morse Micro HaLow stack, DHCP and iPerf 2. The C6 needs compatible ESP-Hosted firmware with Bluetooth enabled. Flashing this project updates the P4 only.

| Hardware | Connection |
| --- | --- |
| ESP32-P4 rev 1.3, 16 MiB flash | Native USB Serial/JTAG for programming and logs |
| ESP32-C6 | SDIO CLK 18, CMD 19, D0–3 on 14–17, reset 54 |
| FGH200M MM8108 | USB via CH334, hub reset 45, radio reset 4, wake 5 |
| RGB pixel and SW5 | GPIO7 GRB, GPIO20 active low |

## Build

Use ESP-IDF 5.5.4 with the RISC-V toolchain. Run these commands from the repository after activating ESP-IDF. Set PORT to the P4 serial device. The project pins the EdgeZ esp-halow fork for MM8108 USB support.

```sh
git submodule update --init --recursive
idf.py build
idf.py -p "$PORT" flash monitor
```

If the registry is unavailable, set P4_HOSTED_COMPONENTS to the absolute path of the components directory in the EdgeZ gateway's firmware_tests/04_idf_p4_wifi_ble_test example and set IDF_COMPONENT_MANAGER=0 before configuring the build. It must contain esp_hosted 2.12.12, esp_wifi_remote 0.16.3 and their dependencies.

The first build creates an ignored sdkconfig.local with a random CONFIG_BENCH_POP. To change the proof after configuration, use `idf.py menuconfig` under **HaLow speed test**, then rebuild and flash. Use a unique proof for each deployed device. Credentials are stored in unencrypted NVS on this development build.

## Provision

1. Use the ESP BLE Prov app and select the PROV_ device named in the USB log. Enter the Security 1 proof from the local sdkconfig.
2. Select a HaLow network or enter its SSID manually. The default radio profile is US with bcf_mf15457.mbin. Use an appropriate regulatory profile for your location. The receiver supports WPA3-SAE or an open network, with power saving off and no forced DTIM10 interval.
3. After DHCP the P4 saves the profile, logs its IPv4 address and starts the listeners. It retries saved profiles after a disconnect. Hold SW5 for five seconds to clear the saved network and reboot into provisioning.

| LED | Meaning |
| --- | --- |
| Flashing blue | Waiting for BLE or joining without a BLE client |
| Solid blue | BLE client connected |
| Green | HaLow has an address and receivers are running |
| Red | Starting up or an error occurred |

## Measure throughput

Run iPerf **2** from the router or a host with a route to the station. Set STATION to the address from the P4 log. Test one stream at a time. Traffic flows toward the P4. Use a trusted LAN or VPN since port 5001 has no authentication.

```sh
iperf -c "$STATION" -p 5001 -t 20 -i 1
iperf -c "$STATION" -p 5001 -u -b 1M -l 1000 -t 20 -i 1
```

For UDP use the server report for received bandwidth, jitter and loss. Increase the offered rate gradually. The receiver supports IPv4, standard iPerf 2 UDP headers and datagrams up to 1600 bytes. iPerf3, reverse and parallel tests are unsupported.

## Checks

```sh
cc tests/controls.c -o /tmp/p4controls && /tmp/p4controls
python3 tests/receiver.py
python3 tests/ble_scan.py "$NAME" --scan
```

The first two checks run locally with a C compiler and iPerf 2. The BLE check needs Bleak, the ESP-IDF Python tools and the advertised device name in NAME. Add `--ssid "$SSID"` to supply a passphrase interactively and provision the device.
