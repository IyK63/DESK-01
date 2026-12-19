"""Read-only DESK-01 monitoring for a Windows PC on a trusted home network."""
import ctypes
import ipaddress
import json
import math
import os
import shutil
import socket
import subprocess
import sys
import threading
import time
from http import HTTPStatus
from http.client import HTTPException
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlsplit
from urllib.request import Request, urlopen

PORT = 5000
FORECAST_URL = (
    "https://api.open-meteo.com/v1/forecast?latitude=24.4539&longitude=54.3773"
    "&current=temperature_2m,relative_humidity_2m,weather_code"
    "&daily=sunrise,sunset&timezone=Asia%2FDubai&forecast_days=1"
)


class FileTime(ctypes.Structure):
    _fields_ = [("low", ctypes.c_uint32), ("high", ctypes.c_uint32)]

    def ticks(self):
        return (self.high << 32) | self.low


class MemoryStatus(ctypes.Structure):
    _fields_ = [
        ("length", ctypes.c_uint32), ("load", ctypes.c_uint32),
        ("total_physical", ctypes.c_uint64), ("available_physical", ctypes.c_uint64),
        ("total_page", ctypes.c_uint64), ("available_page", ctypes.c_uint64),
        ("total_virtual", ctypes.c_uint64), ("available_virtual", ctypes.c_uint64),
        ("available_extended_virtual", ctypes.c_uint64),
    ]


def cpu_percent(before, after):
    idle, kernel, user = (b - a for a, b in zip(before, after))
    total = kernel + user  # GetSystemTimes includes idle ticks in kernel time.
    if total <= 0 or idle < 0 or idle > total:
        raise ValueError("No valid CPU sample")
    return round(100 * (total - idle) / total)


class WindowsCounters:
    def __init__(self):
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        self.get_times = kernel.GetSystemTimes
        self.get_times.argtypes = [ctypes.POINTER(FileTime)] * 3
        self.get_times.restype = ctypes.c_int
        self.get_memory = kernel.GlobalMemoryStatusEx
        self.get_memory.argtypes = [ctypes.POINTER(MemoryStatus)]
        self.get_memory.restype = ctypes.c_int
        self.nvidia_smi = shutil.which("nvidia-smi")
        if not self.nvidia_smi:
            legacy = Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "NVIDIA Corporation" / "NVSMI" / "nvidia-smi.exe"
            self.nvidia_smi = str(legacy) if legacy.is_file() else None

    def times(self):
        idle, kernel, user = FileTime(), FileTime(), FileTime()
        if not self.get_times(ctypes.byref(idle), ctypes.byref(kernel), ctypes.byref(user)):
            raise ctypes.WinError(ctypes.get_last_error())
        return idle.ticks(), kernel.ticks(), user.ticks()

    def gpu(self):
        if not self.nvidia_smi:
            return None
        try:
            result = subprocess.run(
                [self.nvidia_smi, "--query-gpu=utilization.gpu,temperature.gpu",
                 "--format=csv,noheader,nounits"],
                capture_output=True, text=True, timeout=3, check=True,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
            )
            usage, temp = [x.strip() for x in result.stdout.splitlines()[0].split(",")]
            return {"usage": int(usage) if usage.isdecimal() else None,
                    "temperature_c": int(temp) if temp.isdecimal() else None}
        except (OSError, IndexError, ValueError, subprocess.SubprocessError):
            return None

    def sample(self):
        before = self.times()
        time.sleep(0.18)
        cpu = cpu_percent(before, self.times())
        mem = MemoryStatus()
        mem.length = ctypes.sizeof(mem)
        if not self.get_memory(ctypes.byref(mem)):
            raise ctypes.WinError(ctypes.get_last_error())
        gib = 1024 ** 3
        return {
            "cpu": cpu, "ram": mem.load,
            "ram_used_gb": round((mem.total_physical - mem.available_physical) / gib, 2),
            "ram_total_gb": round(mem.total_physical / gib, 2),
            "gpu": self.gpu(),
        }


def forecast_reading(payload):
    current, daily = payload["current"], payload["daily"]
    temp = float(current["temperature_2m"])
    humidity = int(current["relative_humidity_2m"])
    code = int(current["weather_code"])
    if not math.isfinite(temp) or not -100 <= temp <= 80 or not 0 <= humidity <= 100 or not 0 <= code <= 99:
        raise ValueError("Weather outside the expected range")

    def clock(field):
        value = daily[field][0].split("T", 1)[1][:5]
        return time.strftime("%H:%M", time.strptime(value, "%H:%M"))

    # Both keys are intentional: previous DESK-01 sketches used two spellings.
    return {"temperature": temp, "humidity": humidity, "code": code, "weather_code": code,
            "sunrise": clock("sunrise"), "sunset": clock("sunset")}


def download_forecast():
    request = Request(FORECAST_URL, headers={"User-Agent": "DESK-01/1.0", "Accept": "application/json"})
    with urlopen(request, timeout=7) as response:
        return forecast_reading(json.load(response))


class WeatherCache:
    def __init__(self, fetch=download_forecast):
        self.fetch = fetch
        self.lock = threading.Lock()
        self.reading = None
        self.next_try = 0
        self.error = None

    def get(self):
        with self.lock:
            if time.monotonic() >= self.next_try:
                try:
                    self.reading = self.fetch()
                    self.error = None
                    self.next_try = time.monotonic() + 600
                except (OSError, HTTPException, KeyError, ValueError, IndexError, TypeError) as exc:
                    self.error = "Open-Meteo unavailable"
                    self.next_try = time.monotonic() + 30
                    print("Weather:", type(exc).__name__, str(exc), flush=True)
            if self.error and self.reading is None:
                raise RuntimeError(self.error)
            return dict(self.reading, stale=self.error is not None)


class DeskHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        route = urlsplit(self.path).path
        try:
            if route == "/stats":
                status, data = HTTPStatus.OK, self.server.read_stats()
            elif route == "/weather":
                status, data = HTTPStatus.OK, self.server.read_weather()
            elif route == "/":
                status, data = HTTPStatus.OK, {"device": "DESK-01", "feeds": ["/stats", "/weather"]}
            else:
                status, data = HTTPStatus.NOT_FOUND, {"error": "Unknown path", "feeds": ["/stats", "/weather"]}
        except (OSError, ValueError, RuntimeError) as exc:
            print(route, type(exc).__name__, str(exc), flush=True)
            status, data = HTTPStatus.SERVICE_UNAVAILABLE, {"error": str(exc)}
        body = json.dumps(data, allow_nan=False, separators=(",", ":")).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass

    def log_message(self, fmt, *args):
        # One display polls repeatedly. Errors are reported by the data sources above.
        pass


class DeskServer(ThreadingHTTPServer):
    allow_reuse_address = os.name != "nt"

    def __init__(self, address, read_stats, read_weather):
        self.read_stats = read_stats
        self.read_weather = read_weather
        super().__init__(address, DeskHandler)


def lan_addresses():
    candidates = []
    # Ask the local routing table for the default IPv4 interface. No packet is sent.
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.connect(("192.0.2.1", 9))
            candidates.append(sock.getsockname()[0])
    except OSError:
        pass
    try:
        candidates.extend(item[4][0] for item in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET))
    except OSError:
        pass
    addresses = []
    for value in candidates:
        ip = ipaddress.IPv4Address(value)
        if not (ip.is_loopback or ip.is_unspecified or ip.is_link_local) and value not in addresses:
            addresses.append(value)
    return addresses


def make_local_config(firmware, host):
    # Never overwrite a user's configured Wi-Fi or print either credential.
    target = firmware / "Desk01Local.h"
    example = (firmware / "Desk01Example.h").read_text(encoding="utf-8")
    new_text = example.replace('#define DESK_PC_HOST ""', '#define DESK_PC_HOST "{}"'.format(host))
    try:
        with target.open("x", encoding="utf-8") as out:
            out.write(new_text)
    except FileExistsError:
        return False
    return True


def main():
    if os.name != "nt":
        print("Run this launcher on the Windows PC whose CPU, GPU and RAM you want to display.")
        return 1
    addresses = lan_addresses()
    print("DESK-01 | Windows PC monitor")
    print("On this PC: http://127.0.0.1:5000/stats and http://127.0.0.1:5000/weather")
    for addr in addresses:
        print("LAN address:", addr, "  Phone check: http://{}:{}/stats".format(addr, PORT))
    if not addresses:
        print("Connect to your home network. Use ipconfig to find the active adapter's IPv4 address.")
    firmware = Path(__file__).resolve().parents[1] / "DESK01_Portrait"
    try:
        created = make_local_config(firmware, addresses[0] if addresses else "")
        print(("Created" if created else "Using existing"), "DESK01_Portrait/Desk01Local.h")
        print("Set Wi-Fi name/password there. Check DESK_PC_HOST matches your home adapter's LAN address.")
    except OSError as exc:
        print("Copy Desk01Example.h to Desk01Local.h manually:", exc)
    stats = WindowsCounters()
    try:
        server = DeskServer(("0.0.0.0", PORT), stats.sample, WeatherCache().get)
    except OSError as exc:
        print("Could not start the listener on port 5000:", exc)
        print("If another DESK-01 server is running, test its /stats and /weather in your browser.")
        return 1
    print("Ready on port 5000. Leave this window open. Press Ctrl+C to stop.", flush=True)
    with server:
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
