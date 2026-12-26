#!/usr/bin/env python3
"""Lws automation control client and screenshot assertion helpers.

The compositor's --control socket speaks one command per line and answers one
line starting with "ok" or "err" (see docs/DESIGN.md).  This module is both a
small library used by tests/suite.py and a CLI for manual poking:

    tests/control.py --socket /tmp/lws.ctl status
    tests/control.py --socket /tmp/lws.ctl key ctrl+end
    tests/control.py --socket /tmp/lws.ctl click 528 172
    tests/control.py --socket /tmp/lws.ctl screenshot tests/out/shot.png
    tests/control.py --socket /tmp/lws.ctl exit

    tests/control.py pixel tests/out/shot.png 135 175 9b59b6

Screenshots are decoded with Pillow (python3-pil).  The image helpers raise
ImageCheckError with a readable expected/actual description so the suite can
report every failed check.
"""

from __future__ import annotations

import argparse
import os
import socket
import sys
import time
from dataclasses import dataclass

try:  # Pillow is only needed for the image helpers.
    from PIL import Image
except ImportError:  # pragma: no cover - exercised only without python3-pil
    Image = None


class ControlError(RuntimeError):
    """The control socket refused a connection, timed out or replied err."""


class ImageCheckError(AssertionError):
    """A pixel, ink-count or geometry check against a screenshot failed."""


# --- control protocol -------------------------------------------------------

@dataclass
class Status:
    overview: int
    active: int
    selected: int
    tasks: int
    scroll: float


def parse_status(reply: str) -> Status:
    """Parse ``ok overview=1 active=0 selected=0 tasks=3 scroll=0``."""
    if not reply.startswith("ok"):
        raise ControlError(f"status failed: {reply!r}")
    values = {}
    for token in reply.split()[1:]:
        if "=" not in token:
            raise ControlError(f"malformed status reply: {reply!r}")
        key, value = token.split("=", 1)
        values[key] = value
    try:
        return Status(
            overview=int(values["overview"]),
            active=int(values["active"]),
            selected=int(values["selected"]),
            tasks=int(values["tasks"]),
            scroll=float(values["scroll"]),
        )
    except (KeyError, ValueError) as exc:
        raise ControlError(f"malformed status reply {reply!r}: {exc}") from exc


def parse_list(reply: str) -> list[str]:
    """Parse ``ok 3 foot|hmcl|原神``; zero tasks is ``ok 0``."""
    if not reply.startswith("ok"):
        raise ControlError(f"list failed: {reply!r}")
    body = reply[2:].strip()
    if not body:
        raise ControlError(f"malformed list reply: {reply!r}")
    parts = body.split(" ", 1)
    try:
        count = int(parts[0])
    except ValueError as exc:
        raise ControlError(f"malformed list reply {reply!r}: {exc}") from exc
    if count == 0:
        return []
    if len(parts) < 2:
        raise ControlError(f"list reply says {count} tasks but has no titles: {reply!r}")
    titles = parts[1].split("|")
    if len(titles) != count:
        raise ControlError(
            f"list reply count {count} does not match {len(titles)} titles: {reply!r}"
        )
    return titles


class ControlClient:
    """One-command-per-connection client for the Lws control socket."""

    def __init__(self, path: str | os.PathLike[str], timeout: float = 5.0):
        self.path = os.fspath(path)
        self.timeout = timeout

    def command(self, line: str, timeout: float | None = None,
                allow_eof: bool = False) -> str:
        if "\n" in line or "\r" in line:
            raise ValueError("control commands must be one line")
        if " " in self.path:
            raise ControlError(
                f"control socket path contains whitespace, which the line "
                f"protocol cannot address: {self.path!r}"
            )
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        try:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        except OSError as exc:
            raise ControlError(f"cannot create control socket: {exc}") from exc
        with sock:
            remaining = max(0.05, deadline - time.monotonic())
            sock.settimeout(remaining)
            try:
                sock.connect(self.path)
            except OSError as exc:
                raise ControlError(
                    f"cannot connect to control socket {self.path}: {exc}"
                ) from exc
            try:
                sock.sendall((line + "\n").encode("utf-8"))
            except OSError as exc:
                raise ControlError(f"cannot send {line!r}: {exc}") from exc
            buf = bytearray()
            while b"\n" not in buf:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise ControlError(
                        f"timed out after {self.timeout:.1f}s waiting for a reply to {line!r}"
                    )
                sock.settimeout(remaining)
                try:
                    chunk = sock.recv(4096)
                except socket.timeout as exc:
                    raise ControlError(
                        f"timed out after {self.timeout:.1f}s waiting for a reply to {line!r}"
                    ) from exc
                except OSError as exc:
                    raise ControlError(f"cannot read reply to {line!r}: {exc}") from exc
                if not chunk:
                    break
                buf.extend(chunk)
        text = bytes(buf).split(b"\n", 1)[0].decode("utf-8", "replace").rstrip("\r")
        if not text:
            if allow_eof:
                return "ok"
            raise ControlError(f"control socket closed without a reply to {line!r}")
        if text.startswith("err"):
            raise ControlError(f"{line!r} failed: {text}")
        if not text.startswith("ok"):
            raise ControlError(f"unexpected reply to {line!r}: {text!r}")
        return text

    # -- typed commands -----------------------------------------------------

    def status(self, timeout: float | None = None) -> Status:
        return parse_status(self.command("status", timeout=timeout))

    def list(self, timeout: float | None = None) -> list[str]:
        return parse_list(self.command("list", timeout=timeout))

    def key(self, combo: str, timeout: float | None = None) -> None:
        self.command(f"key {combo}", timeout=timeout)

    def click(self, x: float, y: float, timeout: float | None = None) -> None:
        self.command(f"click {x:g} {y:g}", timeout=timeout)

    def move(self, x: float, y: float, timeout: float | None = None) -> None:
        self.command(f"move {x:g} {y:g}", timeout=timeout)

    def scroll(self, notches: float, timeout: float | None = None) -> None:
        self.command(f"scroll {notches:g}", timeout=timeout)

    def touch_down(self, x: float, y: float, timeout: float | None = None) -> None:
        self.command(f"touch down {x:g} {y:g}", timeout=timeout)

    def touch_move(self, x: float, y: float, timeout: float | None = None) -> None:
        self.command(f"touch move {x:g} {y:g}", timeout=timeout)

    def touch_up(self, timeout: float | None = None) -> None:
        self.command("touch up", timeout=timeout)

    def swipe(self, x1: float, y1: float, x2: float, y2: float,
              steps: int | None = None, ms: int | None = None,
              timeout: float | None = None) -> None:
        line = f"swipe {x1:g} {y1:g} {x2:g} {y2:g}"
        if steps is not None:
            line += f" {int(steps)}"
            if ms is not None:
                line += f" {int(ms)}"
        self.command(line, timeout=timeout)

    def screenshot(self, path: str | os.PathLike[str],
                   timeout: float | None = None) -> None:
        path_text = os.fspath(path)
        if any(ch.isspace() for ch in path_text):
            raise ControlError(
                f"screenshot path contains whitespace, which the line protocol "
                f"cannot address: {path_text!r}"
            )
        self.command(f"screenshot {path_text}", timeout=timeout)

    def exit(self, timeout: float | None = None) -> None:
        # The compositor replies ok and then shuts down; tolerate a close that
        # wins the race with our read.
        self.command("exit", timeout=timeout, allow_eof=True)

    def ping(self, timeout: float | None = None) -> None:
        self.command("ping", timeout=timeout)


# --- image helpers ----------------------------------------------------------

def _require_pillow() -> None:
    if Image is None:
        raise RuntimeError(
            "Pillow is required for screenshot checks; install python3-pil "
            "(Debian/Ubuntu) or 'pip install pillow'"
        )


def parse_hex(value: str | int | tuple[int, int, int]) -> tuple[int, int, int]:
    """Accept 'rrggbb', '#rrggbb', 0xRRGGBB or an (r, g, b) tuple."""
    if isinstance(value, tuple):
        if len(value) != 3:
            raise ValueError(f"bad colour tuple: {value!r}")
        return (int(value[0]), int(value[1]), int(value[2]))
    if isinstance(value, int):
        return ((value >> 16) & 0xFF, (value >> 8) & 0xFF, value & 0xFF)
    text = value.strip()
    if text.startswith("#"):
        text = text[1:]
    if text.lower().startswith("0x"):
        text = text[2:]
    if len(text) != 6:
        raise ValueError(f"expected RRGGBB colour, got {value!r}")
    try:
        number = int(text, 16)
    except ValueError as exc:
        raise ValueError(f"expected RRGGBB colour, got {value!r}") from exc
    return ((number >> 16) & 0xFF, (number >> 8) & 0xFF, number & 0xFF)


def rgb_hex(rgb: tuple[int, int, int]) -> str:
    return "#%02x%02x%02x" % (rgb[0], rgb[1], rgb[2])


def load_image(path: str | os.PathLike[str]):
    _require_pillow()
    try:
        with Image.open(path) as image:
            return image.convert("RGB")
    except Exception as exc:  # PIL raises several unrelated subclasses
        raise ImageCheckError(f"cannot decode PNG {path}: {exc}") from exc


def image_size(image) -> tuple[int, int]:
    return image.size


def pixel(image, x: int, y: int) -> tuple[int, int, int]:
    w, h = image.size
    if not (0 <= x < w and 0 <= y < h):
        raise ImageCheckError(f"pixel ({x},{y}) is outside the {w}x{h} image")
    return image.getpixel((x, y))


def colors_close(actual: tuple[int, int, int], expected: tuple[int, int, int],
                 tol: int = 3) -> bool:
    return all(abs(int(a) - int(b)) <= tol for a, b in zip(actual, expected))


def assert_color(image, x: int, y: int, expected, tol: int = 6,
                 what: str = "pixel") -> None:
    exp = parse_hex(expected)
    actual = pixel(image, x, y)
    if not colors_close(actual, exp, tol):
        raise ImageCheckError(
            f"{what}: pixel ({x},{y}) expected {rgb_hex(exp)} (±{tol}), "
            f"got {rgb_hex(actual)}"
        )


def assert_not_color(image, x: int, y: int, unexpected, tol: int = 6,
                     what: str = "pixel") -> None:
    bad = parse_hex(unexpected)
    actual = pixel(image, x, y)
    if colors_close(actual, bad, tol):
        raise ImageCheckError(
            f"{what}: pixel ({x},{y}) should differ from {rgb_hex(bad)}, "
            f"got {rgb_hex(actual)}"
        )


def _crop_box(image, box: tuple[int, int, int, int]):
    w, h = image.size
    x0, y0, x1, y1 = (int(v) for v in box)
    x0 = max(0, min(w, x0))
    y0 = max(0, min(h, y0))
    x1 = max(x0, min(w, x1))
    y1 = max(y0, min(h, y1))
    if x1 <= x0 or y1 <= y0:
        raise ImageCheckError(f"empty crop box {box} for a {w}x{h} image")
    return (x0, y0, x1, y1)


def crop_bytes(image, box: tuple[int, int, int, int]) -> bytes:
    return image.crop(_crop_box(image, box)).tobytes()


def count_near_color(image, box: tuple[int, int, int, int], expected,
                     tol: int = 30) -> int:
    """Count pixels in box (x0,y0,x1,y1 exclusive) within tol per channel."""
    exp = parse_hex(expected)
    crop = image.crop(_crop_box(image, box))
    return sum(
        1
        for r, g, b in crop.getdata()
        if abs(r - exp[0]) <= tol and abs(g - exp[1]) <= tol and abs(b - exp[2]) <= tol
    )


def count_light(image, box: tuple[int, int, int, int], threshold: int = 120) -> int:
    """Count light ink pixels (min channel >= threshold) in a box."""
    crop = image.crop(_crop_box(image, box))
    return sum(1 for r, g, b in crop.getdata() if min(r, g, b) >= threshold)


def count_dark(image, box: tuple[int, int, int, int], max_level: int = 90) -> int:
    """Count dark ink pixels (max channel <= max_level) in a box."""
    crop = image.crop(_crop_box(image, box))
    return sum(1 for r, g, b in crop.getdata() if max(r, g, b) <= max_level)


# --- recent-tasks layout helpers (docs/DESIGN.md) ---------------------------

BG = parse_hex("1a1a1a")
RULE = parse_hex("b0b0b0")
ACCENT = parse_hex("5dade2")
CLOCK_BOX = (360, 40, 720, 112)   # clock text area, above the date
DATE_BOX = (560, 114, 700, 140)   # date text area, below the clock
CLOCK_INK_BOX = CLOCK_BOX
DATE_INK_BOX = DATE_BOX


def overview_layout(width: int, height: int) -> dict:
    """Return the recent-tasks geometry from docs/DESIGN.md for a size."""
    scale = width / 1080.0
    header_h = int(round(150 * scale))
    nominal_row = int(round(140 * scale))
    grid_h = height - header_h
    rows_visible = max(1, grid_h // nominal_row)
    row_h = grid_h / rows_visible
    col_w = width / 4.0
    return {
        "width": width,
        "height": height,
        "scale": scale,
        "header_h": header_h,
        "nominal_row": nominal_row,
        "rows_visible": rows_visible,
        "row_h": row_h,
        "grid_h": grid_h,
        "col_w": col_w,
    }


def cell_geometry(width: int, height: int, index: int, scroll: float = 0.0) -> dict:
    """Geometry of MRU cell ``index`` after scrolling ``scroll`` pixels."""
    layout = overview_layout(width, height)
    col = index % 4
    row = index // 4
    x = col * layout["col_w"]
    y = layout["header_h"] + row * layout["row_h"] - scroll
    return {
        "x": x,
        "y": y,
        "w": layout["col_w"],
        "h": layout["row_h"],
        "cx": x + layout["col_w"] / 2.0,
        "cy": y + 55.0,
        "col": col,
        "row": row,
    }


def ring_points(cx: float, cy: float) -> list[tuple[int, int]]:
    """Safe circle-fill samples: 30 px from the centre, clear of A-Z glyphs.

    The icon initial is 28 px bold and sits over the centre of the circle, so
    sampling the exact centre can hit glyph ink.  These four points are inside
    the r=38 circle and outside every 28 px letter.
    """
    return [
        (int(round(cx)), int(round(cy - 30))),
        (int(round(cx - 30)), int(round(cy))),
        (int(round(cx + 30)), int(round(cy))),
        (int(round(cx)), int(round(cy + 30))),
    ]


def cell_title_box(cell: dict) -> tuple[int, int, int, int]:
    """Title ink box: around baseline cell_y+115, clear of circle and rules."""
    x, y, w, h = cell["x"], cell["y"], cell["w"], cell["h"]
    return (int(x + 14), int(y + 94), int(x + w - 14), int(y + 128))


def cell_close_box(cell: dict) -> tuple[int, int, int, int]:
    """Close-glyph ink box: right edge cell_x+258, baseline cell_y+22."""
    x, y, w, h = cell["x"], cell["y"], cell["w"], cell["h"]
    return (int(x + w - 46), int(y + 4), int(x + w - 4), int(y + 36))


def cell_accent_box(cell: dict) -> tuple[int, int, int, int]:
    """Interior of a cell where the inset selection ring is drawn."""
    x, y, w, h = cell["x"], cell["y"], cell["w"], cell["h"]
    return (int(x + 4), int(y + 4), int(x + w - 4), int(y + h - 4))


def cell_fill_point(cell: dict) -> tuple[int, int]:
    """A point in the cell's empty upper-left area (selection fill sample)."""
    return (int(cell["x"] + 30), int(cell["y"] + 70))


def cell_letter_box(cell: dict) -> tuple[int, int, int, int]:
    """Glyph area inside the circle, used to look for fallback letter ink."""
    cx, cy = cell["cx"], cell["cy"]
    return (int(cx - 22), int(cy - 18), int(cx + 22), int(cy + 18))


# --- CLI --------------------------------------------------------------------

def _default_socket() -> str:
    env = os.environ.get("LWS_CONTROL")
    if env:
        return env
    runtime = os.environ.get("XDG_RUNTIME_DIR", "/tmp")
    return os.path.join(runtime, "control")


def _cli(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Send one command to an Lws control socket.",
        epilog="Run without a command to read commands interactively from a pipe.",
    )
    parser.add_argument("--socket", default=_default_socket(),
                        help="control socket path (default $LWS_CONTROL or "
                             "$XDG_RUNTIME_DIR/control)")
    parser.add_argument("--timeout", type=float, default=5.0)
    parser.add_argument("args", nargs=argparse.REMAINDER,
                        help="command words: status | list | key COMBO | "
                             "click X Y | move X Y | scroll N | touch ... | "
                             "swipe ... | screenshot PATH | exit | ping | "
                             "pixel IMG X Y RRGGBB [TOL]")
    ns = parser.parse_args(argv)
    words = list(ns.args)
    if words and words[0] == "--":
        words = words[1:]
    if not words:
        lines = [line.strip() for line in sys.stdin if line.strip()]
        if not lines:
            parser.print_help(sys.stderr)
            return 2
        client = ControlClient(ns.socket, timeout=ns.timeout)
        for line in lines:
            print(client.command(line))
        return 0
    if words[0] == "pixel":
        if len(words) not in (5, 6):
            parser.error("pixel needs IMG X Y RRGGBB [TOL]")
        try:
            image = load_image(words[1])
            assert_color(image, int(words[2]), int(words[3]), words[4],
                         tol=int(words[5]) if len(words) == 6 else 6)
        except (ImageCheckError, ValueError, RuntimeError) as exc:
            print(f"FAIL: {exc}", file=sys.stderr)
            return 1
        print(f"ok pixel ({words[2]},{words[3]}) = {words[4]}")
        return 0
    client = ControlClient(ns.socket, timeout=ns.timeout)
    try:
        line = " ".join(words)
        print(client.command(line))
    except ControlError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(_cli(sys.argv[1:]))
