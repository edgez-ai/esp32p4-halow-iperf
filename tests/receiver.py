"""Smoke-test the same receiver code on loopback with an iPerf 2 client."""
from pathlib import Path
import subprocess
import tempfile
import select

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as tmp:
    server = Path(tmp) / "receiver"
    subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", root / "main/receiver.c",
                    "-o", server], check=True)
    for mode in ("tcp", "udp"):
        process = subprocess.Popen([server, mode], stdout=subprocess.PIPE)
        try:
            ready, _, _ = select.select([process.stdout], [], [], 15)
            if not ready or process.stdout.readline().strip() != b"ready":
                raise RuntimeError(f"Could not open {mode} port 5001")
            for _ in range(2):
                cmd = ["iperf", "-c", "127.0.0.1", "-t", "1"]
                if mode == "udp":
                    cmd += ["-u", "-b", "1M", "-l", "1000"]
                report = subprocess.check_output(cmd, stderr=subprocess.STDOUT,
                                                 timeout=8, text=True)
                assert "bits/sec" in report and "failed" not in report, report
                if mode == "udp":
                    assert "Server Report" in report and "(0%)" in report, report
                print(report.splitlines()[-1])
        finally:
            process.terminate()
            process.wait()
