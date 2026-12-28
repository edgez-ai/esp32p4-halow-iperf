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

## HaLow test report

With the router's default TCP settings, average throughput rose from **3.30 to 12.51 Mbps** across completed runs (3.8×). The tuned P4 received **12.94 Mbps** in a separate 45-second test. Both builds used 64 HaLow TX blocks and 64 RX blocks.

> **Stability warning** — One of three tuned default TCP runs ended in a reboot. The P4 hit an assertion in the ESP-IDF USB host driver at `usb_dwc_hal_chan_decode_intr` (`usb_dwc_hal.c:519`). It rejoined the AP automatically. The subsequent 45-second run completed, but the cause of the reset remains unresolved.

### Test setup

| | Sender | Receiver |
| --- | --- | --- |
| Hardware | GL-MT3000 with Morse Micro HaLow AP | EdgeZ ESP32-P4 rev 1.3, ESP32-C6 for BLE, FGH200M (MM8108) over USB |
| Software | OpenWrt 23.05.5, Morse 2.9.3, iPerf 2.1.9 | ESP-IDF 5.5.4, Morselib 2.13.1, Morse firmware 2.0.0 |
| Role | Router running the iPerf client | P4 running the iPerf 2 receiver on port 5001 |

The router sent one IPv4 stream directly to the P4 over an 8 MHz HaLow channel centered at 916 MHz with a 2 MHz primary channel. The AP reported average signal levels of −24 dBm before tuning and −23 dBm afterward. The P4 used WPA3-SAE with power saving disabled. These results cover downlink traffic only.

### TCP comparison

The baseline used commit `5f7d3b5`. The tuned build changed three lwIP settings together in [sdkconfig.defaults](sdkconfig.defaults). The test cannot isolate the contribution of each setting.

| Setting | Baseline | Tuned |
| --- | ---: | ---: |
| `CONFIG_LWIP_TCP_SACK_OUT` | Disabled | Enabled |
| `CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS` | 4 | 12 |
| `CONFIG_LWIP_TCP_TMR_INTERVAL` | 250 ms | 100 ms |

Each build ran three pairs of 12-second tests, alternating the router's default send buffer with an explicit `-w 16K` request. The table uses acknowledged TCP payload divided by elapsed time from the router capture, including time to finish sending queued data. Means exclude the interrupted run.

| Build and router option | Run 1 (Mbps) | Run 2 (Mbps) | Run 3 (Mbps) | Mean (Mbps) |
| --- | ---: | ---: | ---: | ---: |
| Baseline, default | 3.06 | 3.78 | 3.05 | 3.30 |
| Tuned, default | 11.45 | Reboot | 13.57 | **12.51** |
| Baseline, `-w 16K` | 10.80 | 10.28 | 10.80 | 10.63 |
| Tuned, `-w 16K` | 9.40 | 10.84 | 10.83 | 10.36 |

With default sender settings, the baseline runs took 21.08–24.55 seconds and showed 16–17 gaps longer than 150 ms between ACKs per run. Both completed tuned runs took 13.37 seconds and showed at most one such gap each. Captures confirmed selective ACKs (SACK) on the tuned build. The improvement is consistent with faster loss recovery. With `-w 16K`, average throughput was slightly lower after tuning.

### UDP reference

These earlier **baseline-only** tests used 1,000-byte datagrams for 10 seconds per rate. The iPerf client rate argument and measured receiver throughput use different units. Loss and jitter come from the server report. UDP was not retested after TCP tuning.

| iPerf `-b` | Received (Mbps) | Packet loss | Jitter (ms) |
| --- | ---: | ---: | ---: |
| `1M` | 1.05 | 0% | 4.556 |
| `3M` | 3.15 | 0% | 3.024 |
| `5M` | 5.21 | 0.66% | 1.822 |
| `7M` | 7.29 | 0.74% | 1.192 |
| `10M` | 10.35 | 1.30% | 0.545 |
| `15M` | 15.68 | 0.23% | 0.048 |

### Repeat the tests

Check the active values in `sdkconfig` before building. An existing file can override `sdkconfig.defaults`. On the router, set `STATION` to the P4's DHCP address and run each command separately. Wait for the P4 to log `TCP RX` before starting the next TCP run. The receiver handles one TCP connection at a time.

```sh
# Repeat this pair three times per build
iperf -e -c "$STATION" -p 5001 -t 12
iperf -e -c "$STATION" -p 5001 -t 12 -w 16K

# Longer default TCP run
iperf -c "$STATION" -p 5001 -t 45 -i 5

# UDP reference sweep
for rate in 1M 3M 5M 7M 10M 15M; do
    iperf -c "$STATION" -p 5001 -u -b "$rate" -l 1000 -t 10
done
```

## Checks

```sh
cc tests/controls.c -o /tmp/p4controls && /tmp/p4controls
python3 tests/receiver.py
python3 tests/ble_scan.py "$NAME" --scan
```

The first two checks run locally with a C compiler and iPerf 2. The BLE check needs Bleak, the ESP-IDF Python tools and the advertised device name in NAME. Add `--ssid "$SSID"` to supply a passphrase interactively and provision the device.
