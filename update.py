"""Wi-Fi update of the clock in two steps.

The 1 MB flash cannot hold the running clock firmware and a new copy of it at the same time,
so the update goes through a small loader:
  1. upload the loader (env:loader), which only joins Wi-Fi and waits for an update
  2. upload the full clock firmware (env:ota)

Usage:  python update.py <clock IP>      e.g.  python update.py 192.168.0.7
"""
import socket
import subprocess
import sys
import time


def pio(*args):
    cmd = [sys.executable, "-m", "platformio", "run", *args]
    print(">", " ".join(cmd[2:]), flush=True)
    return subprocess.call(cmd)


def wait_for_ota(ip, timeout=90):
    """ArduinoOTA answers on UDP 8266 once the clock is back on Wi-Fi; probe with a ping."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        ping = ["ping", "-n" if sys.platform == "win32" else "-c", "1", ip]
        if subprocess.call(ping, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) == 0:
            time.sleep(4)  # let OTA start after Wi-Fi is up
            return True
        time.sleep(2)
    return False


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    ip = sys.argv[1]
    socket.inet_aton(ip)  # simple check that it is an IP address

    if pio("-e", "ota") != 0 or pio("-e", "loader") != 0:  # build both first, so nothing is half-done
        print("Build failed, nothing was uploaded.")
        return 1

    print("\nStep 1/2: loader")
    if pio("-e", "loader", "-t", "upload", "--upload-port", ip) != 0:
        print("Step 1 failed. The clock still runs its old firmware.")
        return 1
    time.sleep(8)
    if not wait_for_ota(ip):
        print("The clock did not come back on Wi-Fi. Check it and run this again.")
        return 1

    print("\nStep 2/2: clock firmware")
    for attempt in range(3):
        if pio("-e", "ota", "-t", "upload", "--upload-port", ip) == 0:
            print("\nDone. The clock restarts with the new firmware.")
            return 0
        print(f"Attempt {attempt + 1} failed, retrying...")
        time.sleep(5)
    print("Step 2 failed. The clock is waiting in the loader; run this again to finish.")
    return 1


if __name__ == "__main__":
    sys.exit(main())
