#!/usr/bin/env python3
"""
key_inject.py — Clickable Dumbphone GUI Keypad + CLI/Script Bridge for ESP32-S3.

Drives hal_input_esp32.c's USB-Serial-JTAG key injector (/dev/ttyACM0) with a
real dumbphone-layout clickable GUI (press-and-hold supported!) plus keyboard
shortcuts and scripted agent mode.

Usage:
    python3 tools/key_inject.py                     # launches clickable GUI
    python3 tools/key_inject.py /dev/ttyACM0        # GUI on explicit port
    python3 tools/key_inject.py --cli /dev/ttyACM0  # raw terminal mode
    python3 tools/key_inject.py --send "OK,DOWN,OK" # scripted / agent mode
"""
from __future__ import annotations

import argparse
import os
import select
import sys
import termios
import time
import tty

TOKEN_MAP = {
    "UP": b"\x1b[A",
    "DOWN": b"\x1b[B",
    "RIGHT": b"\x1b[C",
    "LEFT": b"\x1b[D",
    "OK": b" ",
    "ENTER": b" ",
    "SPACE": b" ",
    "OPT": b"q",
    "OPTIONS": b"q",
    "DEL": b"q",
    "DELETE": b"q",
    "L": b"q",
    "SHOULDER_L": b"q",
    "BACK": b"e",
    "R": b"e",
    "SHOULDER_R": b"e",
    "MENU": b"m",
    "HOME": b"H",
    "CALL": b"c",
    "END": b"E",
    "VOL+": b"+",
    "VOL-": b"-",
    "POWER": b"p",
    "STAR": b"*",
    "HASH": b"#",
}


def encode_token(tok: str) -> bytes:
    tok = tok.strip()
    if not tok:
        return b""
    hold = False
    if tok.upper().startswith("HOLD:"):
        hold = True
        tok = tok[5:].strip()
    upper = tok.upper()
    if upper in TOKEN_MAP:
        payload = TOKEN_MAP[upper]
    elif len(tok) == 1:
        payload = tok.encode("ascii")
    else:
        raise ValueError(f"Unknown key token: {tok!r}")
    return (b"\x01" + payload) if hold else payload


def detect_port(explicit: str | None) -> str | None:
    if explicit:
        return explicit if os.path.exists(explicit) else None
    for cand in ("/dev/ttyACM0", "/dev/ttyACM1", "/dev/ttyUSB0"):
        if os.path.exists(cand):
            return cand
    return None


def open_port(port: str, baud: int = 115200) -> int:
    fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0
    speed = getattr(termios, f"B{baud}", termios.B115200)
    attrs[4] = speed
    attrs[5] = speed
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return fd


def run_script(fd: int, spec: str, delay_ms: int) -> None:
    tokens = [t for t in spec.split(",") if t.strip()]
    for idx, tok in enumerate(tokens):
        raw = encode_token(tok)
        os.write(fd, raw)
        wait_ms = 650 if raw.startswith(b"\x01") else delay_ms
        if idx + 1 < len(tokens):
            time.sleep(wait_ms / 1000.0)


def run_cli(fd: int, monitor: bool) -> None:
    print("Connected. Type keys to drive the board (Ctrl+C to quit).")
    print("  0-9 * # | Arrows/WASD | Space/Enter=OK | q/Backspace=LEFT SHOULDER | e/Esc=RIGHT SHOULDER | m=MENU | H=HOME")
    stdin_fd = sys.stdin.fileno()
    old_tty = termios.tcgetattr(stdin_fd)
    try:
        tty.setraw(stdin_fd)
        while True:
            rlist = [stdin_fd, fd] if monitor else [stdin_fd]
            ready, _, _ = select.select(rlist, [], [], 0.1)
            if stdin_fd in ready:
                data = os.read(stdin_fd, 16)
                if not data or b"\x03" in data:
                    break
                os.write(fd, data)
            if monitor and fd in ready:
                try:
                    out = os.read(fd, 512)
                    if out:
                        os.write(sys.stdout.fileno(), out)
                except BlockingIOError:
                    pass
    finally:
        termios.tcsetattr(stdin_fd, termios.TCSADRAIN, old_tty)
        print("\nDisconnected.")


def run_gui(initial_port: str | None, baud: int) -> None:
    import tkinter as tk

    BG = "#121614"
    SURFACE = "#1e2622"
    SURFACE_HI = "#2c3a33"
    ACCENT = "#22d3ee"
    OK_BG = "#155e75"
    OK_HI = "#0e7490"
    CALL_FG = "#4ade80"
    END_FG = "#f87171"
    TEXT = "#e5ece8"
    DIM = "#8ca096"
    BORDER = "#2e3d36"

    root = tk.Tk()
    root.title("Dumbphone Keypad")
    root.configure(bg=BG)
    root.resizable(False, False)

    state: dict[str, object] = {"fd": None, "port": None, "held": set()}

    def close_fd() -> None:
        fd = state["fd"]
        if fd is not None:
            try:
                os.close(fd)  # type: ignore[arg-type]
            except OSError:
                pass
            state["fd"] = None
            state["port"] = None

    def connect(explicit: str | None = initial_port) -> None:
        close_fd()
        p = detect_port(explicit)
        if not p:
            status_lbl.config(text="No board found (/dev/ttyACM0)", fg=END_FG)
            return
        try:
            state["fd"] = open_port(p, baud)
            state["port"] = p
            status_lbl.config(text=f"Connected: {p}", fg=CALL_FG)
        except OSError as exc:
            status_lbl.config(text=f"{p}: {exc.strerror or exc}", fg=END_FG)

    def send_raw(data: bytes) -> None:
        fd = state["fd"]
        if fd is None:
            connect()
            fd = state["fd"]
        if fd is None:
            return
        try:
            os.write(fd, data)  # type: ignore[arg-type]
        except OSError:
            close_fd()
            status_lbl.config(text="Disconnected — click Reconnect", fg=END_FG)

    def key_down(wire: bytes) -> None:
        # 0x02 prefix = real KEY_DOWN (press-and-hold works like hardware!)
        send_raw(b"\x02" + wire)

    def key_up(wire: bytes) -> None:
        # 0x03 prefix = real KEY_UP
        send_raw(b"\x03" + wire)

    # ---- Top status / reconnect bar ----------------------------------------
    top = tk.Frame(root, bg=BG, padx=10, pady=8)
    top.pack(fill="x")
    status_lbl = tk.Label(top, text="Connecting...", bg=BG, fg=DIM,
                          font=("Sans", 9, "bold"), anchor="w")
    status_lbl.pack(side="left", fill="x", expand=True)
    tk.Button(
        top, text="Reconnect", command=connect,
        bg=SURFACE, fg=TEXT, activebackground=SURFACE_HI, activeforeground=TEXT,
        relief="flat", bd=0, padx=8, pady=3, font=("Sans", 8, "bold"),
        highlightthickness=1, highlightbackground=BORDER,
    ).pack(side="right")

    body = tk.Frame(root, bg=BG, padx=10, pady=4)
    body.pack()

    def make_key(parent: tk.Frame, title: str, sub: str, wire: bytes,
                 row: int, col: int, fg: str = TEXT, bg: str = SURFACE,
                 hi: str = SURFACE_HI, width: int = 8) -> tk.Button:
        label = f"{title}\n{sub}" if sub else title
        btn = tk.Button(
            parent, text=label, width=width, height=2,
            bg=bg, fg=fg, activebackground=hi, activeforeground=fg,
            relief="flat", bd=0, font=("Sans", 10, "bold"),
            highlightthickness=1, highlightbackground=BORDER,
            takefocus=False,
        )
        btn.grid(row=row, column=col, padx=3, pady=3, sticky="nsew")
        btn.bind("<ButtonPress-1>", lambda _e, w=wire: key_down(w))
        btn.bind("<ButtonRelease-1>", lambda _e, w=wire: key_up(w))
        return btn

    # ---- Shoulder / Softkey row --------------------------------------------
    nav = tk.Frame(body, bg=BG)
    nav.pack(fill="x", pady=(0, 6))
    for c in range(3):
        nav.columnconfigure(c, weight=1)

    make_key(nav, "OPT / DEL", "L · q",  b"q", 0, 0, fg=ACCENT)
    make_key(nav, "MENU",      "m",      b"m", 0, 1, fg=TEXT)
    make_key(nav, "BACK",      "R · e",  b"e", 0, 2, fg=ACCENT)

    # ---- D-pad + Call / End + Volume cluster -------------------------------
    make_key(nav, "CALL",      "c",      b"c",     1, 0, fg=CALL_FG)
    make_key(nav, "▲",         "UP",     b"\x1b[A", 1, 1)
    make_key(nav, "END",       "E",      b"E",     1, 2, fg=END_FG)

    make_key(nav, "◀",         "LEFT",   b"\x1b[D", 2, 0)
    make_key(nav, "OK",        "Space",  b" ",     2, 1, fg=TEXT, bg=OK_BG, hi=OK_HI)
    make_key(nav, "▶",         "RIGHT",  b"\x1b[C", 2, 2)

    make_key(nav, "VOL +",     "+",      b"+",     3, 0, fg=DIM)
    make_key(nav, "▼",         "DOWN",   b"\x1b[B", 3, 1)
    make_key(nav, "VOL -",     "-",      b"-",     3, 2, fg=DIM)

    # ---- Divider -----------------------------------------------------------
    tk.Frame(body, bg=BORDER, height=1).pack(fill="x", pady=6)

    # ---- Classic 3x4 T9 Keypad (English + Hebrew legends) ------------------
    t9 = tk.Frame(body, bg=BG)
    t9.pack(fill="x")
    for c in range(3):
        t9.columnconfigure(c, weight=1)

    t9_keys = [
        ("1", ". , ?",      b"1"), ("2", "ABC אבג", b"2"), ("3", "DEF דהו", b"3"),
        ("4", "GHI זחט",    b"4"), ("5", "JKL יכל", b"5"), ("6", "MNO מנס", b"6"),
        ("7", "PQRS עפצ",   b"7"), ("8", "TUV קרש", b"8"), ("9", "WXYZ ת",  b"9"),
        ("*", "+ sym",      b"*"), ("0", "␣",       b"0"), ("#", "mode / עב", b"#"),
    ]
    for idx, (num, sub, wire) in enumerate(t9_keys):
        make_key(t9, num, sub, wire, idx // 3, idx % 3)

    # ---- Bottom utility row ------------------------------------------------
    util = tk.Frame(body, bg=BG)
    util.pack(fill="x", pady=(6, 8))
    util.columnconfigure(0, weight=1)
    util.columnconfigure(1, weight=1)
    make_key(util, "HOME",  "H", b"H", 0, 0, fg=DIM, width=12)
    make_key(util, "POWER", "p", b"p", 0, 1, fg=END_FG, width=12)

    # ---- Keyboard shortcuts while GUI is focused ---------------------------
    kb_map = {
        "Up": b"\x1b[A", "Down": b"\x1b[B", "Left": b"\x1b[D", "Right": b"\x1b[C",
        "w": b"\x1b[A", "s": b"\x1b[B", "a": b"\x1b[D", "d": b"\x1b[C",
        "space": b" ", "Return": b" ",
        "q": b"q", "BackSpace": b"q", "bracketleft": b"q",
        "e": b"e", "Escape": b"e", "bracketright": b"e",
        "m": b"m", "H": b"H", "c": b"c", "E": b"E",
        "plus": b"+", "equal": b"+", "minus": b"-", "p": b"p",
        "asterisk": b"*", "numbersign": b"#",
    }
    for d in "0123456789":
        kb_map[d] = d.encode("ascii")
        kb_map[f"KP_{d}"] = d.encode("ascii")

    def on_key_press(event: tk.Event) -> None:
        wire = kb_map.get(event.keysym) or kb_map.get(event.char)
        if wire:
            # Instant tap for keyboard presses -> frame-skipping burst scroll!
            send_raw(wire)

    root.bind("<KeyPress>", on_key_press)
    root.protocol("WM_DELETE_WINDOW", lambda: (close_fd(), root.destroy()))

    connect()
    root.mainloop()


def main() -> int:
    ap = argparse.ArgumentParser(description="Dumbphone clickable GUI keypad & USB-serial injector.")
    ap.add_argument("port", nargs="?", default=None, help="Serial device (default: auto-detect /dev/ttyACM0)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--send", help="Comma-separated key tokens to send and exit (e.g. '2,2,2,OK' or 'HOLD:#,OK')")
    ap.add_argument("--delay", type=int, default=100, help="Delay between scripted keys in ms (default 100)")
    ap.add_argument("--cli", action="store_true", help="Use raw terminal mode instead of GUI")
    ap.add_argument("--monitor", action="store_true", help="With --cli, also print board serial output")
    args = ap.parse_args()

    if args.send or args.cli:
        port = detect_port(args.port) or "/dev/ttyACM0"
        fd = open_port(port, args.baud)
        try:
            if args.send:
                run_script(fd, args.send, args.delay)
            else:
                run_cli(fd, args.monitor)
        finally:
            os.close(fd)
        return 0

    run_gui(args.port, args.baud)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
