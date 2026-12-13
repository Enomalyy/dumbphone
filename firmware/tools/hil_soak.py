#!/usr/bin/env python3
"""
hil_soak.py — Hardware-in-the-Loop (HIL) test, soak & profiler harness for the
Waveshare ESP32-S3-Touch-LCD-3.5 dumbphone.

Drives the live board over native USB-Serial-JTAG (/dev/ttyACM*) using the
built-in key injector + ENQ (0x05) health probe, parses dp-perf / dp-health
telemetry in real time, catches panics/stack overflows/watchdogs with automatic
addr2line backtrace decoding, checks memory/stack leak & latency budgets, and
outputs a human scorecard plus optional JSON + raw log.

See dumbphone/docs/hil/README.md for full documentation and examples.
"""
from __future__ import annotations

import argparse
import glob
import json
import math
import os
import re
import shutil
import statistics
import subprocess
import sys
import time
from collections import defaultdict
from dataclasses import dataclass, field
from typing import Any

try:
    import serial
except ImportError:
    print("ERROR: pyserial is required (pip install pyserial).", file=sys.stderr)
    sys.exit(3)

HERE = os.path.dirname(os.path.abspath(__file__))
FW_DIR = os.path.dirname(HERE)

# Screen IDs matching firmware/ui/ui_screens.h
SCREEN_NAMES: dict[int, str] = {
    0: "HOME",
    1: "CHATLIST",
    2: "MENU",
    3: "DISPLAY",
    4: "THEME",
    5: "FONT",
    6: "FONT_DETAIL",
    7: "SHORTCUTS",
    8: "SHORTCUT_PICK",
    9: "CALLHIST",
    10: "CONTACTS",
    11: "STUB",
    12: "LOCK",
    13: "CONV",
    14: "FIELD",
    15: "DIAL",
    16: "STORAGE",
    17: "MSG_SETTINGS",
    18: "MSG_ABOUT",
    19: "MSG_GROUPS",
    20: "MSG_CALLS",
    21: "WALLPAPER",
    22: "FLAVOUR_TEXT",
    23: "WIFI",
    24: "WIFI_PASS",
}
SCREEN_IDS = {v: k for k, v in SCREEN_NAMES.items()}

# Key names -> wire bytes accepted by firmware/hal/esp32s3/hal_input_esp32.c
KEY_MAP: dict[str, bytes] = {
    "up":    b"w",
    "down":  b"s",
    "left":  b"a",
    "right": b"d",
    "ok":    b" ",
    "lsk":   b"q",
    "rsk":   b"e",
    "back":  b"e",
    "home":  b"h",
    "call":  b"c",
    "end":   b"E",
    "vol+":  b"+",
    "vol-":  b"-",
    "power": b"P",
    "0": b"0", "1": b"1", "2": b"2", "3": b"3", "4": b"4",
    "5": b"5", "6": b"6", "7": b"7", "8": b"8", "9": b"9",
    "*": b"*", "#": b"#",
}

ENQ_HEALTH = b"\x05"

# Regexes for live UART parsing
RE_PERF = re.compile(
    r"dp-perf:\s+scr=(\d+)\s+total=([\d.]+)ms\s+"
    r"\(in=([\d.]+)\s+drain=([\d.]+)\s+refr=([\d.]+)\s+"
    r"lvgl_cpu=([\d.]+)\s+dma=([\d.]+)\s+x(\d+)\s+(\d+)Kpx\)"
)
RE_HEALTH = re.compile(
    r"dp-health:\s+scr=(\d+)\s+sram=(\d+)\s+sram_min=(\d+)\s+"
    r"psram=(\d+)\s+psram_min=(\d+)\s+ui_hwm=(\d+)\s+net=(\d+)\s+sd=(\d+)"
)
RE_CPU_FREQ = re.compile(r"cpu freq:\s+(\d+)\s+Hz")
RE_IP = re.compile(r"Wi-Fi connected,\s+IP=([\d.]+)")
RE_SD = re.compile(r"SD card mounted at /sdcard")
RE_OFFLINE = re.compile(r"offline store:\s+(\d+)\s+cached chat")
RE_BACKTRACE = re.compile(r"Backtrace:\s+(.+)")
RE_CRASH = re.compile(
    r"(Guru Meditation Error|stack overflow in task|assert failed|"
    r"LoadProhibited|StoreProhibited|InstrFetchProhibited|"
    r"Task watchdog got triggered|abort\(\) was called|CORRUPTED)"
)
RE_LOG_ERR = re.compile(r"^E\s+\(\d+\)\s+([^:]+):\s*(.*)$")

# Benign ESP-IDF boot-time errors before Wi-Fi finishes DHCP
BENIGN_ERR_PATTERNS = (
    "sta is connecting, return error",
    "connect() error: Host is unreachable",
    "Failed to open a new connection: 32772",
    "Error connecting to host",
    "esp_transport_connect() failed with -1",
)


@dataclass
class PerfSample:
    ts: float
    scr: int
    total_ms: float
    in_ms: float
    drain_ms: float
    refr_ms: float
    lvgl_cpu_ms: float
    dma_ms: float
    dma_cnt: int
    dma_kpx: int
    phase: str = ""


@dataclass
class HealthSample:
    ts: float
    scr: int
    sram: int
    sram_min: int
    psram: int
    psram_min: int
    ui_hwm: int
    net: int
    sd: int
    phase: str = ""


@dataclass
class RunState:
    cpu_freq_hz: int | None = None
    wifi_ip: str | None = None
    sd_mounted: bool = False
    cached_chats: int | None = None
    perf: list[PerfSample] = field(default_factory=list)
    health: list[HealthSample] = field(default_factory=list)
    crashes: list[str] = field(default_factory=list)
    backtraces: list[str] = field(default_factory=list)
    decoded_backtraces: list[str] = field(default_factory=list)
    errors: list[str] = field(default_factory=list)
    raw_lines: list[str] = field(default_factory=list)
    screen_assertions: list[dict[str, Any]] = field(default_factory=list)
    current_phase: str = "init"


def find_port(explicit: str | None) -> str:
    if explicit:
        return explicit
    ports = sorted(glob.glob("/dev/ttyACM*") + glob.glob("/dev/ttyUSB*"))
    if not ports:
        print("ERROR: No /dev/ttyACM* or /dev/ttyUSB* device found.", file=sys.stderr)
        sys.exit(3)
    return ports[0]


def find_elf(explicit: str | None) -> str | None:
    if explicit and os.path.isfile(explicit):
        return explicit
    candidates = [
        os.path.join(FW_DIR, "build-hil", "dumbphone.elf"),
        os.path.join(FW_DIR, "build-wa", "dumbphone.elf"),
        os.path.join(FW_DIR, "build", "dumbphone.elf"),
    ]
    existing = [p for p in candidates if os.path.isfile(p)]
    if not existing:
        return None
    return max(existing, key=os.path.getmtime)


def find_addr2line() -> str | None:
    p = shutil.which("xtensa-esp32s3-elf-addr2line")
    if p:
        return p
    hits = sorted(glob.glob(os.path.expanduser(
        "~/.espressif/tools/xtensa-esp-elf/*/xtensa-esp-elf/bin/xtensa-esp32s3-elf-addr2line"
    )))
    return hits[-1] if hits else None


def find_esptool_python() -> str:
    idf_py = os.path.expanduser("~/.espressif/python_env/idf5.5_py3.12_env/bin/python")
    if os.path.isfile(idf_py):
        return idf_py
    return sys.executable


def decode_backtrace(bt_line: str, elf: str | None) -> str:
    if not elf:
        return "(no ELF found to decode backtrace; pass --elf)"
    tool = find_addr2line()
    if not tool:
        return "(xtensa-esp32s3-elf-addr2line not found)"
    addrs = [pair.split(":")[0] for pair in bt_line.split() if pair.startswith("0x4")]
    if not addrs:
        return "(no code addresses in backtrace)"
    try:
        out = subprocess.check_output(
            [tool, "-pfiaC", "-e", elf, *addrs],
            stderr=subprocess.STDOUT,
            text=True,
            timeout=10,
        )
        return out.strip()
    except Exception as e:
        return f"(addr2line failed: {e})"


def build_firmware(build_dir: str) -> str:
    sdkcfg = os.path.join(build_dir, "sdkconfig")
    cmd = (
        f"cd {FW_DIR} && . ./env.sh && "
        f'SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.local" '
        f"idf.py -B {build_dir} -DSDKCONFIG={sdkcfg} app"
    )
    print(f"[hil] building into {build_dir} ...")
    rc = subprocess.call(["bash", "-lc", cmd])
    if rc != 0:
        print(f"ERROR: firmware build failed (exit {rc})", file=sys.stderr)
        sys.exit(1)
    return os.path.join(build_dir, "dumbphone.bin")


def flash_firmware(port: str, bin_path: str) -> None:
    if not os.path.isfile(bin_path):
        print(f"ERROR: firmware binary not found: {bin_path}", file=sys.stderr)
        sys.exit(1)
    py = find_esptool_python()
    print(f"[hil] flashing {bin_path} to {port} ...")
    cmd = [
        py, "-m", "esptool",
        "--chip", "esp32s3",
        "-p", port,
        "-b", "460800",
        "--before", "usb_reset",
        "--after", "hard_reset",
        "write_flash", "0x20000", bin_path,
    ]
    rc = subprocess.call(cmd)
    if rc != 0:
        print(f"ERROR: esptool flash failed (exit {rc})", file=sys.stderr)
        sys.exit(3)


def built_in_scenario(profile: str, loops: int) -> list[dict[str, Any]]:
    if profile == "boot":
        return [
            {"label": "boot_settle", "wait_ms": 6000},
            {"health": True, "wait_ms": 400},
        ]

    if profile == "quick":
        return [
            {"label": "settle", "wait_ms": 2500},
            {"health": True, "wait_ms": 400},
            {"label": "go_home", "key": "home", "wait_ms": 600},
            {"label": "open_menu", "key": "ok", "wait_ms": 800},
            {"label": "open_chats", "key": "ok", "wait_ms": 1200},
            {"health": True, "wait_ms": 300},
            {"label": "chats_scroll_down", "key": "down", "repeat": 6, "delay_ms": 220},
            {"label": "chats_scroll_up", "key": "up", "repeat": 6, "delay_ms": 220},
            {"label": "open_chat", "key": "ok", "wait_ms": 2500},
            {"health": True, "wait_ms": 300},
            {"label": "conv_back_to_nav", "key": "back", "wait_ms": 400},
            {"label": "conv_scroll_up", "key": "up", "repeat": 6, "delay_ms": 220},
            {"label": "conv_scroll_down", "key": "down", "repeat": 6, "delay_ms": 220},
            {"label": "return_home", "key": "home", "wait_ms": 800},
            {"health": True, "wait_ms": 400},
        ]

    if profile == "scroll":
        return [
            {"label": "settle", "wait_ms": 2000},
            {"health": True, "wait_ms": 300},
            {"label": "go_home", "key": "home", "wait_ms": 500},
            {"label": "open_menu", "key": "ok", "wait_ms": 700},
            {"label": "open_chats", "key": "ok", "wait_ms": 1200},
            {"label": "chats_scroll_down", "key": "down", "repeat": 20, "delay_ms": 140},
            {"label": "chats_scroll_up", "key": "up", "repeat": 20, "delay_ms": 140},
            {"health": True, "wait_ms": 300},
            {"label": "open_chat", "key": "ok", "wait_ms": 2500},
            {"label": "conv_nav", "key": "back", "wait_ms": 400},
            {"label": "conv_scroll_up", "key": "up", "repeat": 20, "delay_ms": 140},
            {"label": "conv_scroll_down", "key": "down", "repeat": 20, "delay_ms": 140},
            {"label": "return_home", "key": "home", "wait_ms": 700},
            {"health": True, "wait_ms": 400},
        ]

    if profile == "standard":
        return [
            {"label": "settle", "wait_ms": 3000},
            {"health": True, "wait_ms": 400},
            {"label": "go_home", "key": "home", "wait_ms": 500},
            {"label": "open_menu", "key": "ok", "wait_ms": 800},
            {"label": "menu_cycle", "key": "right", "repeat": 3, "delay_ms": 350},
            {"label": "menu_back_left", "key": "left", "repeat": 3, "delay_ms": 350},
            {"label": "open_chats", "key": "ok", "wait_ms": 1200},
            {"label": "chats_scroll_down", "key": "down", "repeat": 12, "delay_ms": 180},
            {"label": "chats_scroll_up", "key": "up", "repeat": 12, "delay_ms": 180},
            {"label": "open_chat_1", "key": "ok", "wait_ms": 2500},
            {"health": True, "wait_ms": 300},
            {"label": "t9_type_probe", "key": "4", "repeat": 2, "delay_ms": 250},
            {"label": "t9_del", "key": "lsk", "repeat": 2, "delay_ms": 200},
            {"label": "conv_nav", "key": "back", "wait_ms": 400},
            {"label": "conv_scroll_up", "key": "up", "repeat": 10, "delay_ms": 180},
            {"label": "conv_scroll_down", "key": "down", "repeat": 10, "delay_ms": 180},
            {"label": "leave_chat_1", "key": "back", "wait_ms": 800},
            {"label": "next_chat", "key": "down", "wait_ms": 300},
            {"label": "open_chat_2", "key": "ok", "wait_ms": 2500},
            {"health": True, "wait_ms": 300},
            {"label": "return_home", "key": "home", "wait_ms": 800},
            {"health": True, "wait_ms": 400},
        ]

    if profile == "soak":
        steps: list[dict[str, Any]] = [
            {"label": "soak_settle", "wait_ms": 3000},
            {"health": True, "wait_ms": 400},
        ]
        for i in range(1, max(1, loops) + 1):
            tag = f"loop{i}"
            steps.extend([
                {"label": f"{tag}_home", "key": "home", "wait_ms": 500},
                {"label": f"{tag}_menu", "key": "ok", "wait_ms": 700},
                {"label": f"{tag}_chats", "key": "ok", "wait_ms": 1000},
                {"label": f"{tag}_chats_scroll", "key": "down", "repeat": 10, "delay_ms": 150},
                {"label": f"{tag}_chats_up", "key": "up", "repeat": 10, "delay_ms": 150},
                {"label": f"{tag}_open_chat", "key": "ok", "wait_ms": 2200},
                {"label": f"{tag}_nav", "key": "back", "wait_ms": 350},
                {"label": f"{tag}_conv_scroll", "key": "up", "repeat": 8, "delay_ms": 160},
                {"label": f"{tag}_conv_down", "key": "down", "repeat": 8, "delay_ms": 160},
                {"label": f"{tag}_exit_home", "key": "home", "wait_ms": 600},
                {"health": True, "wait_ms": 400},
            ])
        return steps

    raise ValueError(f"Unknown profile: {profile}")


class SerialHarness:
    def __init__(self, port: str, baud: int, elf: str | None, verbose: bool) -> None:
        try:
            self.ser = serial.Serial(port, baud, timeout=0.05, write_timeout=1.0)
        except PermissionError:
            print(
                f"ERROR: Permission denied on {port}. Run via: sg dialout -c \"python3 ...\"",
                file=sys.stderr,
            )
            sys.exit(3)
        except serial.SerialException as e:
            print(f"ERROR: Could not open {port}: {e}", file=sys.stderr)
            sys.exit(3)
        self.elf = elf
        self.verbose = verbose
        self.state = RunState()
        self._buf = ""

    def close(self) -> None:
        try:
            self.ser.close()
        except Exception:
            pass

    def reset_board(self) -> None:
        self.ser.dtr = False
        self.ser.rts = True
        time.sleep(0.12)
        self.ser.rts = False

    def send_bytes(self, data: bytes) -> bool:
        try:
            self.ser.write(data)
            self.ser.flush()
            return True
        except serial.SerialTimeoutException:
            self.state.crashes.append("USB write timeout (device halted or unresponsive)")
            return False

    def pump(self, duration_s: float) -> None:
        end = time.monotonic() + duration_s
        while time.monotonic() < end:
            chunk = self.ser.read(4096)
            if chunk:
                self._feed(chunk.decode("utf-8", errors="replace"))
            else:
                time.sleep(0.01)

    def _feed(self, text: str) -> None:
        self._buf += text
        while "\n" in self._buf:
            line, self._buf = self._buf.split("\n", 1)
            line = line.rstrip("\r")
            self._handle_line(line)

    def _handle_line(self, line: str) -> None:
        self.state.raw_lines.append(line)
        now = time.monotonic()

        if self.verbose:
            print(line, flush=True)

        m = RE_CPU_FREQ.search(line)
        if m:
            self.state.cpu_freq_hz = int(m.group(1))

        m = RE_IP.search(line)
        if m:
            self.state.wifi_ip = m.group(1)

        if RE_SD.search(line):
            self.state.sd_mounted = True

        m = RE_OFFLINE.search(line)
        if m:
            self.state.cached_chats = int(m.group(1))

        m = RE_PERF.search(line)
        if m:
            self.state.perf.append(PerfSample(
                ts=now,
                scr=int(m.group(1)),
                total_ms=float(m.group(2)),
                in_ms=float(m.group(3)),
                drain_ms=float(m.group(4)),
                refr_ms=float(m.group(5)),
                lvgl_cpu_ms=float(m.group(6)),
                dma_ms=float(m.group(7)),
                dma_cnt=int(m.group(8)),
                dma_kpx=int(m.group(9)),
                phase=self.state.current_phase,
            ))

        m = RE_HEALTH.search(line)
        if m:
            self.state.health.append(HealthSample(
                ts=now,
                scr=int(m.group(1)),
                sram=int(m.group(2)),
                sram_min=int(m.group(3)),
                psram=int(m.group(4)),
                psram_min=int(m.group(5)),
                ui_hwm=int(m.group(6)),
                net=int(m.group(7)),
                sd=int(m.group(8)),
                phase=self.state.current_phase,
            ))

        if RE_CRASH.search(line):
            self.state.crashes.append(line)

        m = RE_BACKTRACE.search(line)
        if m:
            bt = m.group(1).strip()
            self.state.backtraces.append(bt)
            decoded = decode_backtrace(bt, self.elf)
            self.state.decoded_backtraces.append(decoded)
            if self.verbose:
                print(f"\n--- DECODED BACKTRACE ---\n{decoded}\n-------------------------", flush=True)

        m = RE_LOG_ERR.match(line)
        if m:
            msg = m.group(2)
            if not any(b in msg for b in BENIGN_ERR_PATTERNS):
                self.state.errors.append(line)

    def run_steps(self, steps: list[dict[str, Any]]) -> None:
        for step in steps:
            if self.state.crashes:
                self.pump(1.0)  # finish reading backtrace
                break
            label = step.get("label", "")
            if label:
                self.state.current_phase = label
                if not self.verbose:
                    print(f"[hil] step: {label}", flush=True)

            if step.get("health"):
                if not self.send_bytes(ENQ_HEALTH):
                    break

            key = step.get("key")
            if key:
                k = key.lower() if len(key) > 1 else key
                wire = KEY_MAP.get(k) or KEY_MAP.get(key)
                if not wire:
                    print(f"WARNING: unknown key '{key}' in scenario", file=sys.stderr)
                else:
                    repeat = int(step.get("repeat", 1))
                    delay_ms = int(step.get("delay_ms", 180))
                    for _ in range(repeat):
                        if not self.send_bytes(wire):
                            break
                        self.pump(delay_ms / 1000.0)
                        if self.state.crashes:
                            break

            wait_ms = int(step.get("wait_ms", 0))
            if wait_ms > 0 and not self.state.crashes:
                self.pump(wait_ms / 1000.0)

            exp = step.get("expect_screen")
            if exp and not self.state.crashes:
                self.send_bytes(ENQ_HEALTH)
                self.pump(0.35)
                want_id = SCREEN_IDS.get(exp.upper(), -1)
                got_id = self.state.health[-1].scr if self.state.health else -1
                self.state.screen_assertions.append({
                    "phase": label,
                    "expected": exp.upper(),
                    "actual": SCREEN_NAMES.get(got_id, str(got_id)),
                    "ok": got_id == want_id,
                })


def percentile(vals: list[float], p: float) -> float:
    if not vals:
        return 0.0
    s = sorted(vals)
    k = (len(s) - 1) * (p / 100.0)
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return s[int(k)]
    return s[f] * (c - k) + s[c] * (k - f)


def evaluate_and_report(state: RunState, args: argparse.Namespace) -> tuple[int, dict[str, Any]]:
    failures: list[str] = []
    warnings: list[str] = []

    # 1. Crashes / panics / stack overflows
    if state.crashes:
        failures.append(f"CRASH/PANIC detected ({len(state.crashes)} event(s))")

    # 2. Boot invariants
    if state.cpu_freq_hz is not None and state.cpu_freq_hz < 240_000_000:
        failures.append(f"CPU freq {state.cpu_freq_hz // 1_000_000} MHz < 240 MHz")
    if args.require_sd and not (state.sd_mounted or any(h.sd == 1 for h in state.health)):
        failures.append("SD card not mounted")
    if args.require_wifi and not (state.wifi_ip or any(h.net == 2 for h in state.health)):
        failures.append("Wi-Fi not connected")

    # 3. Screen assertions
    for sa in state.screen_assertions:
        if not sa["ok"]:
            failures.append(f"screen mismatch at {sa['phase']}: expected {sa['expected']}, got {sa['actual']}")

    # 4. Memory & stack health
    mem_summary: dict[str, Any] = {}
    if state.health:
        first, last = state.health[0], state.health[-1]
        min_sram = min(h.sram_min for h in state.health)
        min_psram = min(h.psram_min for h in state.health)
        min_hwm = min(h.ui_hwm for h in state.health)
        sram_leak_b = first.sram - last.sram
        psram_leak_b = first.psram - last.psram
        mem_summary = {
            "samples": len(state.health),
            "sram_start_b": first.sram,
            "sram_end_b": last.sram,
            "sram_min_b": min_sram,
            "sram_leak_b": sram_leak_b,
            "psram_start_b": first.psram,
            "psram_end_b": last.psram,
            "psram_min_b": min_psram,
            "psram_leak_b": psram_leak_b,
            "ui_stack_hwm_min_b": min_hwm,
        }
        if min_sram < args.min_sram_kb * 1024:
            failures.append(f"SRAM min {min_sram // 1024} KB < {args.min_sram_kb} KB")
        if min_psram < args.min_psram_kb * 1024:
            failures.append(f"PSRAM min {min_psram // 1024} KB < {args.min_psram_kb} KB")
        if min_hwm < args.min_stack_hwm:
            failures.append(f"UI stack HWM {min_hwm} B < {args.min_stack_hwm} B")
        if len(state.health) >= 2 and sram_leak_b > args.max_sram_leak_kb * 1024:
            failures.append(f"SRAM leak +{sram_leak_b / 1024:.1f} KB > {args.max_sram_leak_kb} KB")
        if len(state.health) >= 2 and psram_leak_b > args.max_psram_leak_kb * 1024:
            failures.append(f"PSRAM leak +{psram_leak_b / 1024:.1f} KB > {args.max_psram_leak_kb} KB")
    else:
        warnings.append("No dp-health samples received (is firmware built with dp-health?)")

    # 5. Per-screen perf breakdown
    by_scr: dict[int, list[PerfSample]] = defaultdict(list)
    for s in state.perf:
        by_scr[s.scr].append(s)

    perf_summary: dict[str, Any] = {}
    for scr, samples in sorted(by_scr.items()):
        name = SCREEN_NAMES.get(scr, f"SCR_{scr}")
        totals = [s.total_ms for s in samples]
        cpus = [s.lvgl_cpu_ms for s in samples]
        dmas = [s.dma_ms for s in samples]
        drains = [s.drain_ms for s in samples]
        refrs = [s.refr_ms for s in samples]
        perf_summary[name] = {
            "count": len(samples),
            "total_p50_ms": round(percentile(totals, 50), 1),
            "total_p95_ms": round(percentile(totals, 95), 1),
            "total_max_ms": round(max(totals), 1),
            "lvgl_cpu_p95_ms": round(percentile(cpus, 95), 1),
            "dma_p95_ms": round(percentile(dmas, 95), 1),
            "drain_max_ms": round(max(drains), 1),
            "refr_max_ms": round(max(refrs), 1),
        }

    # Check scroll-phase budget if scroll samples exist
    scroll_totals = [s.total_ms for s in state.perf if "scroll" in s.phase]
    if scroll_totals:
        sp95 = percentile(scroll_totals, 95)
        if sp95 > args.max_scroll_p95_ms:
            failures.append(
                f"scroll p95 {sp95:.1f} ms > budget {args.max_scroll_p95_ms:.1f} ms"
            )

    # Check open-phase budget if open samples exist
    open_totals = [s.total_ms for s in state.perf if "open" in s.phase]
    if open_totals:
        omax = max(open_totals)
        if omax > args.max_open_ms:
            failures.append(
                f"screen open max {omax:.1f} ms > budget {args.max_open_ms:.1f} ms"
            )

    # 6. Unexpected ESP_LOGE errors
    if state.errors:
        msg = f"{len(state.errors)} unexpected ESP_LOGE line(s)"
        if args.allow_errors:
            warnings.append(msg)
        else:
            failures.append(msg)

    # Print human scorecard
    print("\n================ HIL SCORECARD ================")
    print(f"Profile: {args.profile if not args.scenario else args.scenario}")
    if state.cpu_freq_hz:
        print(f"CPU:     {state.cpu_freq_hz // 1_000_000} MHz")
    if state.wifi_ip:
        print(f"Wi-Fi:   {state.wifi_ip}")
    if state.sd_mounted or any(h.sd == 1 for h in state.health):
        print("SD:      mounted")
    if state.cached_chats is not None:
        print(f"Chats:   {state.cached_chats} cached")

    if mem_summary:
        print("\nMemory & Stack (dp-health):")
        print(
            f"  SRAM:   start={mem_summary['sram_start_b']//1024} KB  "
            f"end={mem_summary['sram_end_b']//1024} KB  "
            f"min={mem_summary['sram_min_b']//1024} KB  "
            f"delta={-mem_summary['sram_leak_b']/1024:+.1f} KB"
        )
        print(
            f"  PSRAM:  start={mem_summary['psram_start_b']//1024} KB  "
            f"end={mem_summary['psram_end_b']//1024} KB  "
            f"min={mem_summary['psram_min_b']//1024} KB  "
            f"delta={-mem_summary['psram_leak_b']/1024:+.1f} KB"
        )
        print(f"  UI HWM: min={mem_summary['ui_stack_hwm_min_b']} B free stack")

    if perf_summary:
        print("\nFrame Latency by Screen (frames >= 20 ms):")
        print(f"  {'SCREEN':<12} {'N':>4} {'P50':>7} {'P95':>7} {'MAX':>8} {'CPU95':>7} {'DMA95':>7} {'DRAIN':>7} {'REFR':>7}")
        for name, d in perf_summary.items():
            print(
                f"  {name:<12} {d['count']:>4} {d['total_p50_ms']:>6.1f}m "
                f"{d['total_p95_ms']:>6.1f}m {d['total_max_ms']:>7.1f}m "
                f"{d['lvgl_cpu_p95_ms']:>6.1f}m {d['dma_p95_ms']:>6.1f}m "
                f"{d['drain_max_ms']:>6.1f}m {d['refr_max_ms']:>6.1f}m"
            )
    else:
        print("\nFrame Latency: all frames < 20 ms (50+ FPS)!")

    if scroll_totals:
        print(
            f"\nScroll Latency: n={len(scroll_totals)}  "
            f"p50={percentile(scroll_totals, 50):.1f}ms  "
            f"p95={percentile(scroll_totals, 95):.1f}ms  "
            f"max={max(scroll_totals):.1f}ms"
        )

    if state.crashes:
        print("\nCRASHES / PANICS:")
        for c in state.crashes:
            print(f"  ! {c}")
        for bt in state.decoded_backtraces:
            print("  Decoded backtrace:")
            for l in bt.splitlines():
                print(f"    {l}")

    if state.errors:
        print(f"\nESP_LOGE ({len(state.errors)}):")
        for e in state.errors[:10]:
            print(f"  E {e}")

    if warnings:
        print("\nWARNINGS:")
        for w in warnings:
            print(f"  * {w}")

    if failures:
        print("\nRESULT: FAIL")
        for f in failures:
            print(f"  - {f}")
        exit_code = 2 if state.crashes else 1
    else:
        print("\nRESULT: PASS")
        exit_code = 0
    print("===============================================\n")

    report = {
        "result": "PASS" if exit_code == 0 else "FAIL",
        "exit_code": exit_code,
        "profile": args.profile,
        "scenario": args.scenario,
        "cpu_freq_hz": state.cpu_freq_hz,
        "wifi_ip": state.wifi_ip,
        "sd_mounted": state.sd_mounted,
        "cached_chats": state.cached_chats,
        "memory": mem_summary,
        "perf_by_screen": perf_summary,
        "scroll_p95_ms": round(percentile(scroll_totals, 95), 1) if scroll_totals else None,
        "open_max_ms": round(max(open_totals), 1) if open_totals else None,
        "crashes": state.crashes,
        "decoded_backtraces": state.decoded_backtraces,
        "errors": state.errors,
        "warnings": warnings,
        "failures": failures,
    }
    return exit_code, report


def run_monitor(harness: SerialHarness, duration: float | None) -> int:
    print("[hil] live monitor active (Ctrl-C to exit; sending ENQ health probe every 10 s)...")
    t0 = time.monotonic()
    last_enq = 0.0
    try:
        while True:
            now = time.monotonic()
            if duration and (now - t0) >= duration:
                break
            if now - last_enq >= 10.0:
                harness.send_bytes(ENQ_HEALTH)
                last_enq = now
            harness.pump(0.25)
    except KeyboardInterrupt:
        print("\n[hil] monitor stopped.")
    return 2 if harness.state.crashes else 0


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description="ESP32-S3 Hardware-in-the-Loop (HIL) test, soak & profiler harness."
    )
    p.add_argument("--port", help="Serial port (default: auto-detect /dev/ttyACM*)")
    p.add_argument("--baud", type=int, default=115200, help="Baud rate (default: 115200)")
    p.add_argument("--build", action="store_true", help="Build firmware in isolated build-hil/ first")
    p.add_argument("--flash", action="store_true", help="Flash firmware before running scenario")
    p.add_argument("--build-dir", default=os.path.join(FW_DIR, "build-hil"),
                   help="Isolated IDF build dir for --build/--flash (default: firmware/build-hil)")
    p.add_argument("--elf", help="Path to dumbphone.elf for automatic crash backtrace decoding")
    p.add_argument("--reset", action="store_true", help="Hardware-reset the board via RTS before running")
    p.add_argument("--profile", default="quick",
                   choices=["boot", "quick", "standard", "scroll", "soak"],
                   help="Built-in test profile (default: quick)")
    p.add_argument("--loops", type=int, default=5, help="Loop count for --profile soak (default: 5)")
    p.add_argument("--scenario", help="Path to custom JSON scenario file (overrides --profile)")
    p.add_argument("--monitor", action="store_true", help="Live UART monitor with auto crash decoding")
    p.add_argument("--duration", type=float, default=None, help="Duration in seconds for --monitor")
    p.add_argument("-v", "--verbose", action="store_true", help="Stream all raw UART lines to stdout")

    # Budgets & assertions
    p.add_argument("--max-scroll-p95-ms", type=float, default=150.0)
    p.add_argument("--max-open-ms", type=float, default=2000.0)
    p.add_argument("--min-sram-kb", type=int, default=64)
    p.add_argument("--min-psram-kb", type=int, default=3200)
    p.add_argument("--min-stack-hwm", type=int, default=2048)
    p.add_argument("--max-sram-leak-kb", type=int, default=16)
    p.add_argument("--max-psram-leak-kb", type=int, default=64)
    p.add_argument("--require-wifi", action="store_true", help="Fail if Wi-Fi is not connected")
    p.add_argument("--require-sd", action="store_true", help="Fail if SD card is not mounted")
    p.add_argument("--allow-errors", action="store_true", help="Warn instead of fail on ESP_LOGE")

    # Output artifacts
    p.add_argument("--json", dest="json_out", help="Write structured JSON scorecard to path")
    p.add_argument("--log", dest="log_out", help="Write full raw UART log to path")
    return p.parse_args()


def main() -> int:
    args = parse_args()

    bin_path = os.path.join(args.build_dir, "dumbphone.bin")
    if args.build:
        bin_path = build_firmware(args.build_dir)

    port = find_port(args.port)
    if args.flash:
        flash_firmware(port, bin_path)
        time.sleep(1.5)

    elf = find_elf(args.elf or os.path.join(args.build_dir, "dumbphone.elf"))
    harness = SerialHarness(port, args.baud, elf, verbose=args.verbose or args.monitor)

    try:
        if args.reset and not args.flash:
            harness.reset_board()

        if args.monitor:
            rc = run_monitor(harness, args.duration)
            if args.log_out:
                with open(args.log_out, "w", encoding="utf-8") as f:
                    f.write("\n".join(harness.state.raw_lines) + "\n")
            return rc

        if args.scenario:
            with open(args.scenario, encoding="utf-8") as f:
                steps = json.load(f)
        else:
            steps = built_in_scenario(args.profile, args.loops)

        harness.run_steps(steps)
        rc, report = evaluate_and_report(harness.state, args)

        if args.json_out:
            with open(args.json_out, "w", encoding="utf-8") as f:
                json.dump(report, f, indent=2)
                f.write("\n")
        if args.log_out:
            with open(args.log_out, "w", encoding="utf-8") as f:
                f.write("\n".join(harness.state.raw_lines) + "\n")
        return rc
    finally:
        harness.close()


if __name__ == "__main__":
    raise SystemExit(main())
