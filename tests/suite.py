#!/usr/bin/env python3
"""Lws integration test suite (launched by tests/run-tests.sh).

Three compositor instances are exercised against the real binary (host build
or the ARM64 package binary under qemu-aarch64-static + an Android 10 bionic
sysroot):

  main   1080x570  T1 empty overview, T2 MRU/arrows/Enter/Esc, T4 close x and
                   the 500 ms fallback, T6 clock update, T7 exit screenshot
  icons  1080x570  T3 xdg_toplevel_icon_v1 pattern/solid icons vs fallback
  scroll 1080x300  T5 touch swipe scrolling, arrow auto-scroll, touch tap and
                   wheel scrolling

Screenshots and process logs are written to tests/out/.  Checks are collected
so one failed pixel does not hide the rest; an operational failure (control
socket, timeout, missing screenshot) aborts only its instance group.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import time
from contextlib import contextmanager
from pathlib import Path

try:
    from PIL import Image
except ImportError:  # pragma: no cover - CI installs python3-pil
    Image = None

import control
from control import (
    ACCENT,
    BG,
    CLOCK_BOX,
    DATE_BOX,
    RULE,
    ControlClient,
    ControlError,
    cell_accent_box,
    cell_close_box,
    cell_fill_point,
    cell_geometry,
    cell_letter_box,
    cell_title_box,
    colors_close,
    count_dark,
    count_light,
    count_near_color,
    crop_bytes,
    load_image,
    parse_hex,
    pixel,
    rgb_hex,
    ring_points,
)

ROOT = Path(__file__).resolve().parent.parent
PALETTE = {
    "A": "c0392b",
    "D": "27ae60",
    "F": "9b59b6",
    "H": "8b5a2b",
    "N": "2980b9",
    "Y": "d4af37",
    "Z": "3498db",
}
SELECTED_RING_MIN = 80  # an inset rounded ring has well over 1000 accent pixels
CLIENT_READY_TIMEOUT = 15.0
LWS_READY_TIMEOUT = 15.0
STATUS_TIMEOUT = 5.0


class TestError(RuntimeError):
    """A test precondition or operational step failed."""


# --- reporting --------------------------------------------------------------

class Runner:
    def __init__(self) -> None:
        self.checks = 0
        self.failures: list[str] = []

    def check(self, ok: bool, message: str) -> bool:
        self.checks += 1
        if not ok:
            self.failures.append(message)
            print(f"  FAIL: {message}")
        return ok

    def color(self, image, x: int, y: int, expected, what: str,
              tol: int = 8) -> bool:
        exp = parse_hex(expected)
        actual = pixel(image, x, y)
        ok = colors_close(actual, exp, tol)
        return self.check(
            ok,
            f"{what}: ({x},{y}) expected {rgb_hex(exp)} (±{tol}), got {rgb_hex(actual)}",
        )

    def not_bg(self, image, x: int, y: int, what: str, tol: int = 4) -> bool:
        actual = pixel(image, x, y)
        return self.check(
            not colors_close(actual, BG, tol),
            f"{what}: ({x},{y}) should not be background {rgb_hex(BG)}, "
            f"got {rgb_hex(actual)}",
        )


@contextmanager
def section(runner: Runner, name: str):
    before = len(runner.failures)
    try:
        yield
    except Exception as exc:  # noqa: BLE001 - report anything loudly
        runner.failures.append(f"{name}: {type(exc).__name__}: {exc}")
        print(f"FAIL {name}: {type(exc).__name__}: {exc}")
        raise
    else:
        failed = len(runner.failures) - before
        if failed == 0:
            print(f"PASS {name}")
        else:
            print(f"FAIL {name} ({failed} failed check{'s' if failed != 1 else ''})")


# --- process management -----------------------------------------------------

def tail(path: Path, lines: int = 25) -> str:
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        return f"<cannot read {path}: {exc}>"
    chunks = text.splitlines()
    return "\n".join(chunks[-lines:]) if chunks else "<empty>"


def wait_until(desc: str, predicate, timeout: float = 10.0,
               interval: float = 0.04) -> None:
    deadline = time.monotonic() + timeout
    last_error = None
    while True:
        try:
            if predicate():
                return
        except TestError:
            raise
        except Exception as exc:  # noqa: BLE001 - transient socket/PIL errors
            last_error = exc
        if time.monotonic() >= deadline:
            message = f"timed out after {timeout:.1f}s waiting for {desc}"
            if last_error is not None:
                message += f" (last error: {last_error})"
            raise TestError(message)
        time.sleep(interval)


class Client:
    def __init__(self, name: str, proc: subprocess.Popen, log_path: Path,
                 ready_file: Path, log_file) -> None:
        self.name = name
        self.proc = proc
        self.log_path = log_path
        self.ready_file = ready_file
        self.log_file = log_file

    def wait_ready(self, timeout: float = CLIENT_READY_TIMEOUT) -> None:
        def ready() -> bool:
            code = self.proc.poll()
            if code is not None:
                raise TestError(
                    f"client {self.name} exited before ready (code {code}):\n"
                    f"{tail(self.log_path)}"
                )
            if not self.ready_file.exists():
                return False
            try:
                marker = self.ready_file.read_text(encoding="utf-8", errors="replace")
            except OSError:
                return False
            if "ready" not in marker:
                return False
            try:
                log = self.log_path.read_text(encoding="utf-8", errors="replace")
            except OSError:
                return False
            return "ready" in log

        wait_until(f"client {self.name} ready", ready, timeout=timeout)

    def wait_exit(self, timeout: float = 6.0) -> int:
        try:
            return self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired as exc:
            raise TestError(
                f"client {self.name} did not exit within {timeout:.1f}s:\n"
                f"{tail(self.log_path)}"
            ) from exc

    def wait_log(self, needle: str, timeout: float = 5.0) -> None:
        def found() -> bool:
            if not self.log_path.exists():
                return False
            return needle in self.log_path.read_text(encoding="utf-8", errors="replace")

        wait_until(f"client {self.name} log containing {needle!r}", found,
                   timeout=timeout)

    def alive(self) -> bool:
        return self.proc.poll() is None

    def terminate(self) -> None:
        if self.proc.poll() is None:
            try:
                self.proc.terminate()
            except ProcessLookupError:
                pass
            try:
                self.proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                try:
                    self.proc.kill()
                except ProcessLookupError:
                    pass
                try:
                    self.proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    pass
        if self.log_file is not None:
            try:
                self.log_file.close()
            except OSError:
                pass
            self.log_file = None


class LwsInstance:
    def __init__(self, ctx: "TestContext", name: str, size: str,
                 exit_screenshot: str, exit_after: int = 30) -> None:
        self.ctx = ctx
        self.name = name
        self.size = size
        self.exit_after = exit_after
        self.runtime = ctx.runtime_root / f"rt-{name}"
        self.runtime.mkdir(parents=True, exist_ok=True)
        os.chmod(self.runtime, 0o700)
        self.wayland_display = "wayland-test"
        self.control_path = self.runtime / "control"
        self.exit_screenshot = ctx.out_dir / exit_screenshot
        self.log_path = ctx.out_dir / f"lws-{name}.log"
        self.ctl = ControlClient(str(self.control_path), timeout=5.0)
        self.proc: subprocess.Popen | None = None
        self.log_file = None
        self.clients: list[Client] = []

    def _env(self) -> dict[str, str]:
        env = dict(os.environ)
        env["XDG_RUNTIME_DIR"] = str(self.runtime)
        env["LANG"] = "C.UTF-8"
        env["LC_ALL"] = "C.UTF-8"
        env.pop("WAYLAND_DISPLAY", None)
        env.pop("WAYLAND_SOCKET", None)
        env.pop("WAYLAND_DEBUG", None)
        return env

    def _client_env(self) -> dict[str, str]:
        env = self._env()
        env["WAYLAND_DISPLAY"] = self.wayland_display
        return env

    def _assert_alive(self) -> None:
        if self.proc is None:
            raise TestError(f"lws {self.name} was not started")
        code = self.proc.poll()
        if code is not None:
            raise TestError(
                f"lws {self.name} exited early with code {code}:\n"
                f"{tail(self.log_path)}"
            )

    def start(self) -> "LwsInstance":
        if self.exit_screenshot.exists():
            self.exit_screenshot.unlink()
        backend = os.environ.get("LWS_TEST_BACKEND", "headless").strip() or "headless"
        if backend == "nested":
            parent = os.environ.get("LWS_TEST_PARENT_DISPLAY", "")
            backend_args = ["--backend=wayland"]
            if parent:
                backend_args += ["--parent-display", parent]
        else:
            backend_args = ["--no-output"]
        command = self.ctx.lws_prefix() + backend_args + [
            "--size",
            self.size,
            "--socket",
            self.wayland_display,
            "--control",
            str(self.control_path),
            "--screenshot",
            str(self.exit_screenshot),
            "--exit-after",
            str(self.exit_after),
            # Screenshots are asserted pixel by pixel; the software pointer is
            # a cosmetic overlay and the suite uses control clicks, so disable
            # it to keep the captured frames deterministic.
            "--no-cursor",
        ]
        self.log_file = open(self.log_path, "wb")
        try:
            self.proc = subprocess.Popen(
                command,
                cwd=str(self.ctx.root),
                env=self._env(),
                stdout=self.log_file,
                stderr=subprocess.STDOUT,
                start_new_session=True,
            )
        except OSError as exc:
            raise TestError(f"cannot start lws ({' '.join(command)}): {exc}") from exc

        socket_path = self.runtime / self.wayland_display

        def ready() -> bool:
            self._assert_alive()
            if not socket_path.exists() or not self.control_path.exists():
                return False
            try:
                self.ctl.status(timeout=0.5)
                return True
            except ControlError:
                return False

        wait_until(f"lws {self.name} socket, control socket and status",
                   ready, timeout=LWS_READY_TIMEOUT)
        return self

    def spawn(self, name: str, title: str, color: str, icon: str | None = None,
              icon_color: str | None = None, stay: bool = False,
              close_after: int | None = None,
              app_id: str | None = None) -> Client:
        ready_file = self.runtime / f"ready-{name}"
        if ready_file.exists():
            ready_file.unlink()
        log_path = self.ctx.out_dir / f"client-{name}.log"
        command = [
            str(self.ctx.client_bin),
            "--title",
            title,
            "--app-id",
            app_id or f"lws.test.{name}",
            "--color",
            color,
            "--ready-file",
            str(ready_file),
        ]
        if icon:
            command += ["--icon", icon]
        if icon_color:
            command += ["--icon-color", icon_color]
        if stay:
            command += ["--stay"]
        if close_after is not None:
            command += ["--close-after", str(close_after)]
        log_file = open(log_path, "wb")
        try:
            proc = subprocess.Popen(
                command,
                cwd=str(self.ctx.root),
                env=self._client_env(),
                stdout=log_file,
                stderr=subprocess.STDOUT,
                start_new_session=True,
            )
        except OSError as exc:
            log_file.close()
            raise TestError(f"cannot start test-window {name}: {exc}") from exc
        client = Client(name, proc, log_path, ready_file, log_file)
        self.clients.append(client)
        client.wait_ready()
        return client

    def shot(self, name: str, settle: float = 0.10):
        """Take a screenshot via the control socket and save it to tests/out."""
        if settle > 0:
            time.sleep(settle)
        stage = self.runtime / f"shot-{name}.png"
        if stage.exists():
            stage.unlink()
        self.ctl.screenshot(str(stage), timeout=15.0)

        def valid() -> bool:
            if not stage.exists() or stage.stat().st_size < 16:
                return False
            try:
                with Image.open(stage) as image:
                    image.load()
                return True
            except Exception:  # noqa: BLE001 - partial PNG while writing
                return False

        wait_until(f"screenshot {name}", valid, timeout=10.0)
        destination = self.ctx.out_dir / f"{name}.png"
        shutil.copyfile(stage, destination)
        return load_image(destination)

    def exit(self, timeout: float = 8.0) -> int:
        if self.proc is None:
            raise TestError(f"lws {self.name} was not started")
        self.ctl.exit()
        try:
            return self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired as exc:
            raise TestError(
                f"lws {self.name} did not exit within {timeout:.1f}s after the "
                f"control exit command:\n{tail(self.log_path)}"
            ) from exc

    def stop(self) -> None:
        for client in self.clients:
            client.terminate()
        if self.proc is not None and self.proc.poll() is None:
            try:
                self.proc.terminate()
            except ProcessLookupError:
                pass
            try:
                self.proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                try:
                    self.proc.kill()
                except ProcessLookupError:
                    pass
                try:
                    self.proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    pass
        if self.log_file is not None:
            try:
                self.log_file.close()
            except OSError:
                pass
            self.log_file = None


class TestContext:
    def __init__(self, mode: str, lws_bin: Path, client_bin: Path, qemu: str,
                 root: Path, out_dir: Path, runtime_root: Path) -> None:
        self.mode = mode
        self.lws_bin = lws_bin
        self.client_bin = client_bin
        self.qemu = qemu
        self.root = root
        self.out_dir = out_dir
        self.runtime_root = runtime_root

    def lws_prefix(self) -> list[str]:
        if self.mode == "qemu":
            prefix = [self.qemu]
            sysroot = (os.environ.get("LWS_QEMU_SYSROOT") or
                       os.environ.get("LWS_ANDROID_SYSROOT"))
            if sysroot:
                prefix += ["-L", sysroot]
            prefix.append(str(self.lws_bin))
            return prefix
        return [str(self.lws_bin)]


# --- status helpers ---------------------------------------------------------

def _status_matches(status: control.Status, expect: dict) -> bool:
    for key, want in expect.items():
        if key == "scroll_gt":
            if not (status.scroll > want):
                return False
        elif key == "scroll":
            if abs(status.scroll - want) > 0.51:
                return False
        elif getattr(status, key) != want:
            return False
    return True


def wait_status(inst: LwsInstance, desc: str, timeout: float = STATUS_TIMEOUT,
                **expect) -> control.Status:
    deadline = time.monotonic() + timeout
    last = None
    last_error = None
    while True:
        try:
            status = inst.ctl.status()
        except ControlError as exc:
            status = None
            last_error = exc
        if status is not None:
            if _status_matches(status, expect):
                return status
            last = status
        if time.monotonic() >= deadline:
            detail = (f"last status: {last}" if last is not None
                      else f"last error: {last_error}")
            raise TestError(
                f"timed out after {timeout:.1f}s waiting for {desc} "
                f"({expect}); {detail}"
            )
        time.sleep(0.04)


def check_status(runner: Runner, inst: LwsInstance, what: str,
                 **expect) -> control.Status:
    status = inst.ctl.status()
    for key, want in expect.items():
        if key == "scroll_gt":
            got = status.scroll
            ok = got > want
            text = f"scroll={got:g}, expected > {want:g}"
        elif key == "scroll":
            got = status.scroll
            ok = abs(got - want) <= 0.51
            text = f"scroll={got:g}, expected {want:g} (±0.5)"
        else:
            got = getattr(status, key)
            ok = got == want
            text = f"{key}={got}, expected {want}"
        runner.check(ok, f"{what}: {text}")
    return status


def check_list(runner: Runner, inst: LwsInstance, expected: list[str],
               what: str) -> None:
    actual = inst.ctl.list()
    runner.check(actual == expected,
                 f"{what}: list expected {expected}, got {actual}")


# --- screenshot checks ------------------------------------------------------

def check_size(runner: Runner, image, width: int, height: int, what: str) -> None:
    actual = image.size
    runner.check(actual == (width, height),
                 f"{what}: screenshot size {actual}, expected {(width, height)}")


def check_clock_date(runner: Runner, image, what: str,
                     min_clock: int = 80, min_date: int = 20) -> None:
    clock_ink = count_light(image, CLOCK_BOX, 120)
    date_ink = count_light(image, DATE_BOX, 120)
    runner.check(clock_ink >= min_clock,
                 f"{what}: clock ink count {clock_ink} in {CLOCK_BOX}, "
                 f"expected >= {min_clock}")
    runner.check(date_ink >= min_date,
                 f"{what}: date ink count {date_ink} in {DATE_BOX}, "
                 f"expected >= {min_date}")


def check_letter_ink(runner: Runner, image, width: int, height: int,
                     index: int, scroll: float, expect_ink: bool,
                     what: str) -> None:
    cell = cell_geometry(width, height, index, scroll)
    box = cell_letter_box(cell)
    dark = count_dark(image, box, 90)
    if expect_ink:
        runner.check(dark >= 10,
                     f"{what}: expected fallback letter ink inside circle "
                     f"(box {box}), found {dark} dark px")
    else:
        runner.check(dark == 0,
                     f"{what}: expected no fallback letter ink inside circle "
                     f"(box {box}), found {dark} dark px")


def check_fallback_circle(runner: Runner, image, width: int, height: int,
                          index: int, scroll: float, letter: str,
                          what: str, expect_ink: bool = True) -> None:
    if letter not in PALETTE:
        raise TestError(f"no reference palette colour for letter {letter!r}")
    expected = parse_hex(PALETTE[letter])
    cell = cell_geometry(width, height, index, scroll)
    for n, (x, y) in enumerate(ring_points(cell["cx"], cell["cy"])):
        runner.color(image, x, y, expected,
                     f"{what} ({letter}) circle ring {n}", tol=10)
    if expect_ink is not None:
        check_letter_ink(runner, image, width, height, index, scroll,
                         expect_ink, what)


def check_icon(runner: Runner, image, width: int, height: int, index: int,
               scroll: float, center_color: str, ring_color: str,
               what: str) -> None:
    cell = cell_geometry(width, height, index, scroll)
    runner.color(image, int(round(cell["cx"])), int(round(cell["cy"])),
                 center_color, f"{what} icon centre", tol=10)
    for n, (x, y) in enumerate(ring_points(cell["cx"], cell["cy"])):
        runner.color(image, x, y, ring_color, f"{what} icon ring {n}", tol=10)
    check_letter_ink(runner, image, width, height, index, scroll, False, what)


def check_cell_text(runner: Runner, image, width: int, height: int,
                    index: int, scroll: float, what: str,
                    title: bool = True, close: bool = True) -> None:
    cell = cell_geometry(width, height, index, scroll)
    title_box = cell_title_box(cell)
    title_ink = count_light(image, title_box, 120)
    if title:
        runner.check(title_ink >= 8,
                     f"{what}: title ink count {title_ink} in {title_box}, "
                     f"expected >= 8")
    else:
        runner.check(title_ink == 0,
                     f"{what}: expected no title ink in {title_box}, "
                     f"found {title_ink}")
    close_box = cell_close_box(cell)
    close_ink = count_near_color(image, close_box, RULE, 32)
    if close:
        runner.check(close_ink >= 4,
                     f"{what}: close glyph ink {close_ink} in {close_box}, "
                     f"expected >= 4")
    else:
        runner.check(close_ink == 0,
                     f"{what}: expected no close glyph ink in {close_box}, "
                     f"found {close_ink}")


def _accent_count(image, cell: dict) -> int:
    return count_near_color(image, cell_accent_box(cell), ACCENT, 20)


def check_selected_cell(runner: Runner, image, width: int, height: int,
                        index: int, scroll: float, what: str) -> None:
    cell = cell_geometry(width, height, index, scroll)
    accents = _accent_count(image, cell)
    runner.check(accents >= SELECTED_RING_MIN,
                 f"{what}: selection accent count {accents} in cell {index}, "
                 f"expected >= {SELECTED_RING_MIN}")
    fx, fy = cell_fill_point(cell)
    fill = pixel(image, fx, fy)
    runner.check(not colors_close(fill, BG, 2),
                 f"{what}: selection fill at ({fx},{fy}) is still background "
                 f"{rgb_hex(fill)}")
    runner.check(sum(fill) >= sum(BG) + 6,
                 f"{what}: selection fill at ({fx},{fy}) = {rgb_hex(fill)} is "
                 f"not lighter than background {rgb_hex(BG)}")
    runner.check(not colors_close(fill, ACCENT, 25),
                 f"{what}: selection fill at ({fx},{fy}) = {rgb_hex(fill)} "
                 f"looks like the accent ring")


def check_unselected_cell(runner: Runner, image, width: int, height: int,
                          index: int, scroll: float, what: str) -> None:
    cell = cell_geometry(width, height, index, scroll)
    accents = _accent_count(image, cell)
    runner.check(accents <= 5,
                 f"{what}: unselected cell {index} has {accents} accent px")
    fx, fy = cell_fill_point(cell)
    runner.color(image, fx, fy, BG, f"{what}: unselected fill", tol=2)


def check_empty_cell(runner: Runner, image, width: int, height: int,
                     index: int, scroll: float, what: str) -> None:
    cell = cell_geometry(width, height, index, scroll)
    cx, cy = int(round(cell["cx"])), int(round(cell["cy"]))
    runner.color(image, cx, cy, BG, f"{what}: empty cell centre", tol=3)
    for n, (x, y) in enumerate(ring_points(cell["cx"], cell["cy"])):
        runner.color(image, x, y, BG, f"{what}: empty cell ring {n}", tol=3)
    check_cell_text(runner, image, width, height, index, scroll, what,
                    title=False, close=False)


# --- T1: empty overview -----------------------------------------------------

def test_t1_empty(inst: LwsInstance, r: Runner) -> None:
    with section(r, "T1 empty overview layout"):
        check_status(r, inst, "T1 initial desktop", overview=0, tasks=0,
                     active=-1, selected=-1)
        inst.ctl.key("ctrl+end")
        wait_status(inst, "T1 enter overview", overview=1, tasks=0, active=-1,
                    selected=-1, scroll=0)
        check_list(r, inst, [], "T1 list")
        image = inst.shot("t1-empty-overview")
        check_size(r, image, 1080, 570, "T1")
        for x, y in [(10, 10), (1070, 10), (500, 400), (10, 560)]:
            r.color(image, x, y, BG, f"T1 background ({x},{y})", tol=2)
        # Outer border (pixels 0..1 and 1078..1079, 0..1 and 568..569) and
        # 2 px rules at the SVG coordinates.
        for x, y in [(1, 1), (1078, 1), (1, 569), (1078, 569),
                     (1, 300), (1078, 300), (500, 1), (500, 569)]:
            r.color(image, x, y, RULE, f"T1 border ({x},{y})", tol=6)
        for x, y in [(500, 150), (200, 150), (900, 150),
                     (270, 300), (540, 300), (810, 300),
                     (500, 290), (500, 430)]:
            r.color(image, x, y, RULE, f"T1 rule ({x},{y})", tol=6)
        check_clock_date(r, image, "T1")
        left_ink = count_light(image, (10, 10, 300, 140), 120)
        r.check(left_ink == 0,
                f"T1: header left side should be empty, found {left_ink} light px")
        for index in range(4):
            check_empty_cell(r, image, 1080, 570, index, 0,
                             f"T1 empty cell {index}")
        inst.ctl.key("esc")
        wait_status(inst, "T1 Esc leaves overview", overview=0, tasks=0,
                    active=-1, selected=-1)


# --- T2: MRU, arrows, Enter, Esc, Ctrl+End --------------------------------

def test_t2_mru(inst: LwsInstance, r: Runner) -> tuple[Client, Client, Client]:
    with section(r, "T2 MRU windows, arrows, Enter, Esc, Ctrl+End"):
        # Open oldest to newest: 原神, hmcl, foot.  MRU is [foot, hmcl, 原神],
        # so the grid is the a.svg order F,H,Y and the desktop shows foot (red).
        yuanshen = inst.spawn("t2-yuanshen", "原神", "3498db")
        hmcl = inst.spawn("t2-hmcl", "hmcl", "27ae60")
        foot = inst.spawn("t2-foot", "foot", "e74c3c")
        wait_status(inst, "T2 three windows mapped", overview=0, tasks=3,
                    active=0, selected=-1)
        check_list(r, inst, ["foot", "hmcl", "原神"], "T2 initial MRU")

        image = inst.shot("t2-desktop-newest-red")
        check_size(r, image, 1080, 570, "T2 desktop")
        for x, y in [(540, 285), (10, 10), (1070, 560), (540, 80)]:
            r.color(image, x, y, "e74c3c",
                    f"T2 desktop should show newest foot (red) at ({x},{y})")
        r.check(not colors_close(pixel(image, 540, 285), parse_hex("3498db"), 20),
                "T2 desktop still shows the old blue window")
        r.check(not colors_close(pixel(image, 540, 285), parse_hex("27ae60"), 20),
                "T2 desktop still shows the old green window")

        inst.ctl.key("ctrl+end")
        wait_status(inst, "T2 enter overview", overview=1, tasks=3, active=0,
                    selected=0, scroll=0)
        image = inst.shot("t2-overview-fhy")
        check_size(r, image, 1080, 570, "T2 overview")
        r.color(image, 10, 10, BG, "T2 overview background", tol=2)
        r.color(image, 500, 150, RULE, "T2 header divider", tol=6)
        r.color(image, 270, 300, RULE, "T2 vertical rule", tol=6)
        check_clock_date(r, image, "T2 overview")
        check_fallback_circle(r, image, 1080, 570, 0, 0, "F", "T2 cell 0 foot")
        check_fallback_circle(r, image, 1080, 570, 1, 0, "H", "T2 cell 1 hmcl")
        check_fallback_circle(r, image, 1080, 570, 2, 0, "Y", "T2 cell 2 原神")
        check_empty_cell(r, image, 1080, 570, 3, 0, "T2 empty cell 3")
        check_selected_cell(r, image, 1080, 570, 0, 0, "T2 selected cell 0")
        for index in (1, 2, 3):
            check_unselected_cell(r, image, 1080, 570, index, 0,
                                  f"T2 unselected cell {index}")
        for index in (0, 1, 2):
            check_cell_text(r, image, 1080, 570, index, 0,
                            f"T2 cell {index} title/close")
        check_cell_text(r, image, 1080, 570, 3, 0, "T2 empty cell 3 text",
                        title=False, close=False)

        # Right moves selection 0 -> 1; accent and fill follow it.
        inst.ctl.key("right")
        wait_status(inst, "T2 right selects 1", overview=1, selected=1)
        image = inst.shot("t2-selected-1")
        check_selected_cell(r, image, 1080, 570, 1, 0, "T2 selected cell 1")
        check_unselected_cell(r, image, 1080, 570, 0, 0, "T2 cell 0 after right")
        check_unselected_cell(r, image, 1080, 570, 2, 0, "T2 cell 2 after right")
        check_empty_cell(r, image, 1080, 570, 3, 0, "T2 cell 3 after right")

        # Spatial clamp: right at index 2 stays 2; down/up at index 1 stay 1;
        # left goes back to 0.
        inst.ctl.key("right")
        wait_status(inst, "T2 right selects 2", selected=2)
        inst.ctl.key("right")
        time.sleep(0.06)
        check_status(r, inst, "T2 right clamps at last task", selected=2)
        inst.ctl.key("left")
        wait_status(inst, "T2 left selects 1", selected=1)
        inst.ctl.key("down")
        time.sleep(0.06)
        check_status(r, inst, "T2 down clamps (no row below)", selected=1)
        inst.ctl.key("up")
        time.sleep(0.06)
        check_status(r, inst, "T2 up clamps (no row above)", selected=1)

        # Enter activates hmcl; it moves to the MRU front and the desktop shows
        # its green content.
        inst.ctl.key("enter")
        wait_status(inst, "T2 Enter activates hmcl", overview=0, tasks=3,
                    active=0, selected=-1)
        check_list(r, inst, ["hmcl", "foot", "原神"], "T2 MRU after Enter")
        image = inst.shot("t2-desktop-hmcl-green")
        check_size(r, image, 1080, 570, "T2 desktop after Enter")
        for x, y in [(540, 285), (10, 10), (1070, 560), (540, 80)]:
            r.color(image, x, y, "27ae60",
                    f"T2 desktop after Enter should be hmcl green at ({x},{y})")
        r.check(not colors_close(pixel(image, 540, 285), parse_hex("e74c3c"), 20),
                "T2 desktop after Enter still shows foot red")

        # Re-entering overview selects the active window at its new MRU index 0.
        inst.ctl.key("ctrl+end")
        wait_status(inst, "T2 enter overview after Enter", overview=1, tasks=3,
                    active=0, selected=0, scroll=0)
        image = inst.shot("t2-overview-after-enter")
        check_fallback_circle(r, image, 1080, 570, 0, 0, "H", "T2 reordered cell 0")
        check_fallback_circle(r, image, 1080, 570, 1, 0, "F", "T2 reordered cell 1")
        check_fallback_circle(r, image, 1080, 570, 2, 0, "Y", "T2 reordered cell 2")
        check_empty_cell(r, image, 1080, 570, 3, 0, "T2 reordered empty cell 3")
        check_selected_cell(r, image, 1080, 570, 0, 0, "T2 reordered selection")

        # Esc leaves without switching: foot is selected but hmcl stays active.
        inst.ctl.key("right")
        wait_status(inst, "T2 select foot in reordered grid", selected=1)
        inst.ctl.key("esc")
        wait_status(inst, "T2 Esc leaves without switching", overview=0, tasks=3,
                    active=0, selected=-1)
        check_list(r, inst, ["hmcl", "foot", "原神"], "T2 MRU after Esc")
        image = inst.shot("t2-desktop-esc-keeps-hmcl")
        r.color(image, 540, 285, "27ae60", "T2 Esc should keep hmcl green")
        r.check(not colors_close(pixel(image, 540, 285), parse_hex("e74c3c"), 20),
                "T2 Esc switched to foot red instead of leaving without switching")

        # Ctrl+End while overview leaves to the selected task (foot).
        inst.ctl.key("ctrl+end")
        wait_status(inst, "T2 overview before Ctrl+End switch", overview=1,
                    selected=0, active=0, scroll=0)
        inst.ctl.key("right")
        wait_status(inst, "T2 select foot", selected=1)
        inst.ctl.key("ctrl+end")
        wait_status(inst, "T2 Ctrl+End activates selected foot", overview=0,
                    tasks=3, active=0, selected=-1)
        check_list(r, inst, ["foot", "hmcl", "原神"],
                   "T2 MRU after Ctrl+End switch")
        image = inst.shot("t2-desktop-foot-red")
        r.color(image, 540, 285, "e74c3c",
                "T2 Ctrl+End switch should show foot red on the desktop")

        # Leave the main instance in overview with [foot, hmcl, 原神], selected 0,
        # which is the T4 starting state.
        inst.ctl.key("ctrl+end")
        wait_status(inst, "T2 enter overview for T4", overview=1, tasks=3,
                    active=0, selected=0, scroll=0)
        return foot, hmcl, yuanshen


# --- T4: close x, selected close, 500 ms fallback ---------------------------

def test_t4_close(inst: LwsInstance, r: Runner, foot: Client, hmcl: Client,
                  yuanshen: Client) -> Client:
    with section(r, "T4 close button, selected close, 500 ms fallback"):
        # Cells: 0 foot(F), 1 hmcl(H), 2 原神(Y); close cell 1 (hmcl).
        check_status(r, inst, "T4 starting state", overview=1, tasks=3,
                     active=0, selected=0)
        inst.ctl.click(528, 172)
        code = hmcl.wait_exit(timeout=8.0)
        r.check(code == 0, f"T4 hmcl client exit code {code}, expected 0")
        hmcl.wait_log("closed")
        wait_status(inst, "T4 close cell 1 removes hmcl", overview=1, tasks=2,
                    active=0, selected=0, scroll=0)
        check_list(r, inst, ["foot", "原神"], "T4 list after closing hmcl")
        image = inst.shot("t4-close-cell1")
        check_size(r, image, 1080, 570, "T4 close cell 1")
        check_fallback_circle(r, image, 1080, 570, 0, 0, "F",
                              "T4 cell 0 foot remains")
        check_fallback_circle(r, image, 1080, 570, 1, 0, "Y",
                              "T4 原神 shifts into cell 1")
        check_empty_cell(r, image, 1080, 570, 2, 0, "T4 empty cell 2")
        check_empty_cell(r, image, 1080, 570, 3, 0, "T4 empty cell 3")
        check_selected_cell(r, image, 1080, 570, 0, 0, "T4 selected cell 0")
        for index in (1, 2, 3):
            check_unselected_cell(r, image, 1080, 570, index, 0,
                                  f"T4 unselected cell {index}")
        for index in (0, 1):
            check_cell_text(r, image, 1080, 570, index, 0,
                            f"T4 occupied cell {index} text")
        for index in (2, 3):
            check_cell_text(r, image, 1080, 570, index, 0,
                            f"T4 empty cell {index} text", title=False,
                            close=False)

        # Closing the selected (and active) cell 0 closes foot; 原神 becomes the
        # active window and selection clamps to the new index 0.
        inst.ctl.click(258, 172)
        code = foot.wait_exit(timeout=8.0)
        r.check(code == 0, f"T4 foot client exit code {code}, expected 0")
        foot.wait_log("closed")
        wait_status(inst, "T4 close selected cell removes foot", overview=1,
                    tasks=1, active=0, selected=0, scroll=0)
        check_list(r, inst, ["原神"], "T4 list after closing foot")
        image = inst.shot("t4-close-selected")
        check_size(r, image, 1080, 570, "T4 close selected")
        check_fallback_circle(r, image, 1080, 570, 0, 0, "Y",
                              "T4 原神 now at cell 0")
        for index in (1, 2, 3):
            check_empty_cell(r, image, 1080, 570, index, 0,
                             f"T4 empty cell {index} after selected close")
        check_selected_cell(r, image, 1080, 570, 0, 0,
                            "T4 selection clamps to 原神")
        check_cell_text(r, image, 1080, 570, 0, 0, "T4 原神 title/close")

        # A new window exits overview and becomes active.
        stubborn = inst.spawn("t4-stubborn", "Stubborn", "6b8e23", stay=True,
                              close_after=9000)
        wait_status(inst, "T4 new window exits overview", overview=0, tasks=2,
                    active=0, selected=-1)
        check_list(r, inst, ["Stubborn", "原神"], "T4 list with Stubborn")
        image = inst.shot("t4-stubborn-desktop")
        r.color(image, 540, 285, "6b8e23",
                "T4 Stubborn should be the fullscreen active window")
        inst.ctl.key("ctrl+end")
        wait_status(inst, "T4 overview with Stubborn", overview=1, tasks=2,
                    active=0, selected=0, scroll=0)
        image = inst.shot("t4-stubborn-overview")
        check_fallback_circle(r, image, 1080, 570, 1, 0, "Y",
                              "T4 Stubborn overview 原神 at cell 1")
        r.not_bg(image, 135, 175, "T4 Stubborn fallback circle in cell 0")
        check_selected_cell(r, image, 1080, 570, 0, 0,
                            "T4 Stubborn selected")
        # Close Stubborn: it ignores xdg_toplevel.close, so the 500 ms fallback
        # must remove the task while the client stays connected.
        inst.ctl.click(258, 172)
        start = time.monotonic()
        wait_status(inst, "T4 fallback removes Stubborn", tasks=1, overview=1,
                    active=0, selected=0, scroll=0, timeout=4.0)
        elapsed = time.monotonic() - start
        r.check(stubborn.alive(),
                "T4 Stubborn client should still be alive after the fallback")
        check_list(r, inst, ["原神"], "T4 list after fallback removal")
        image = inst.shot("t4-fallback")
        check_size(r, image, 1080, 570, "T4 fallback")
        check_fallback_circle(r, image, 1080, 570, 0, 0, "Y",
                              "T4 原神 after fallback")
        for index in (1, 2, 3):
            check_empty_cell(r, image, 1080, 570, index, 0,
                             f"T4 empty cell {index} after fallback")
        check_selected_cell(r, image, 1080, 570, 0, 0,
                            "T4 selection after fallback")
        check_cell_text(r, image, 1080, 570, 0, 0, "T4 原神 text after fallback")
        print(f"  info: T4 fallback removal observed after {elapsed:.2f}s "
              f"(contract: 500 ms)")
        stubborn.terminate()
        return stubborn


# --- T6: clock --------------------------------------------------------------

def test_t6_clock(inst: LwsInstance, r: Runner) -> None:
    with section(r, "T6 clock updates once per second"):
        check_status(r, inst, "T6 state", overview=1, tasks=1, active=0,
                     selected=0, scroll=0)
        image0 = inst.shot("t6-clock-0", settle=0.15)
        check_size(r, image0, 1080, 570, "T6 clock t0")
        check_clock_date(r, image0, "T6 clock t0")
        check_fallback_circle(r, image0, 1080, 570, 0, 0, "Y",
                              "T6 原神 cell 0")
        check_empty_cell(r, image0, 1080, 570, 1, 0, "T6 empty cell 1")
        check_selected_cell(r, image0, 1080, 570, 0, 0, "T6 selection")
        first_clock = crop_bytes(image0, CLOCK_BOX)
        changed = False
        image1 = None
        deadline = time.monotonic() + 7.0
        while time.monotonic() < deadline:
            time.sleep(0.35)
            image1 = inst.shot("t6-clock-1", settle=0.05)
            if crop_bytes(image1, CLOCK_BOX) != first_clock:
                changed = True
                break
        r.check(changed,
                "T6 clock region did not change within 7s "
                "(expects the header clock to tick every second)")
        if image1 is not None:
            check_clock_date(r, image1, "T6 clock t1")
            check_fallback_circle(r, image1, 1080, 570, 0, 0, "Y",
                                  "T6 原神 still at cell 0")
            check_selected_cell(r, image1, 1080, 570, 0, 0,
                                "T6 selection after clock tick")


# --- T7: exit screenshot ----------------------------------------------------

def test_t7_exit(inst: LwsInstance, r: Runner) -> None:
    with section(r, "T7 exit writes --screenshot"):
        if inst.exit_screenshot.exists():
            inst.exit_screenshot.unlink()
        code = inst.exit()
        r.check(code == 0, f"T7 lws exit code {code}, expected 0")

        def written() -> bool:
            if not inst.exit_screenshot.exists():
                return False
            try:
                with Image.open(inst.exit_screenshot) as image:
                    image.load()
                return True
            except Exception:  # noqa: BLE001
                return False

        wait_until("T7 exit screenshot", written, timeout=8.0)
        image = load_image(inst.exit_screenshot)
        check_size(r, image, 1080, 570, "T7 exit screenshot")
        r.color(image, 10, 10, BG, "T7 exit screenshot background", tol=2)
        r.color(image, 500, 150, RULE, "T7 exit screenshot header rule", tol=6)
        check_clock_date(r, image, "T7 exit screenshot")
        check_fallback_circle(r, image, 1080, 570, 0, 0, "Y",
                              "T7 原神 at cell 0")
        check_empty_cell(r, image, 1080, 570, 1, 0, "T7 empty cell 1")
        check_selected_cell(r, image, 1080, 570, 0, 0, "T7 selection")


# --- T3: icon protocol ------------------------------------------------------

def run_icons_group(ctx: TestContext, r: Runner) -> None:
    inst = LwsInstance(ctx, "icons", "1080x570", exit_screenshot="t3-exit.png")
    try:
        inst.start()
        with section(r, "T3 xdg_toplevel_icon_v1 pattern/solid vs fallback"):
            # Open NoIcon first, then IconTest (pattern), then SolidIcon (solid)
            # so MRU is [SolidIcon, IconTest, NoIcon].
            inst.spawn("t3-noicon", "NoIcon", "607d8b")
            wait_status(inst, "T3 first window", overview=0, tasks=1, active=0)
            inst.spawn("t3-icontest", "IconTest", "455a64", icon="pattern")
            wait_status(inst, "T3 two windows", overview=0, tasks=2, active=0)
            inst.spawn("t3-solid", "SolidIcon", "37474f", icon="solid",
                       icon_color="ff00ff")
            wait_status(inst, "T3 three windows", overview=0, tasks=3, active=0,
                        selected=-1)
            check_list(r, inst, ["SolidIcon", "IconTest", "NoIcon"],
                       "T3 MRU order")
            inst.ctl.key("ctrl+end")
            wait_status(inst, "T3 enter overview", overview=1, tasks=3,
                        active=0, selected=0, scroll=0)
            image = inst.shot("t3-icons")
            check_size(r, image, 1080, 570, "T3 overview")
            r.color(image, 10, 10, BG, "T3 background", tol=2)
            r.color(image, 500, 150, RULE, "T3 header divider", tol=6)
            check_clock_date(r, image, "T3 overview")

            # Cell 0: SolidIcon, solid magenta (--icon-color ff00ff).
            check_icon(r, image, 1080, 570, 0, 0, "ff00ff", "ff00ff",
                       "T3 solid icon")
            # Cell 1: IconTest, green background + white diagonal stripe:
            # centre white, ring points green.
            check_icon(r, image, 1080, 570, 1, 0, "ffffff", "00c853",
                       "T3 pattern icon")
            # Cell 2: NoIcon, no icon buffer -> letter N fallback on #2980b9.
            check_fallback_circle(r, image, 1080, 570, 2, 0, "N",
                                  "T3 no-icon fallback")
            check_empty_cell(r, image, 1080, 570, 3, 0, "T3 empty cell 3")
            check_selected_cell(r, image, 1080, 570, 0, 0,
                                "T3 selected cell 0")
            for index in (1, 2, 3):
                check_unselected_cell(r, image, 1080, 570, index, 0,
                                      f"T3 unselected cell {index}")
            for index in (0, 1, 2):
                check_cell_text(r, image, 1080, 570, index, 0,
                                f"T3 cell {index} title/close")
            check_cell_text(r, image, 1080, 570, 3, 0, "T3 empty cell 3 text",
                            title=False, close=False)

            # The real icons must not look like the fallback circle: pattern
            # ring is green, not N blue; no letter ink over the icon.
            pattern_ring = pixel(image, 405, 175)
            fallback_ring = pixel(image, 675, 175)
            r.check(not colors_close(pattern_ring, fallback_ring, 30),
                    f"T3 pattern icon ring {rgb_hex(pattern_ring)} should "
                    f"differ from fallback ring {rgb_hex(fallback_ring)}")
            r.check(count_dark(image, cell_letter_box(
                        cell_geometry(1080, 570, 1, 0)), 90) == 0,
                    "T3 pattern icon should not have fallback letter ink")
            r.check(count_dark(image, cell_letter_box(
                        cell_geometry(1080, 570, 2, 0)), 90) >= 10,
                    "T3 no-icon fallback circle should have letter ink")
        with section(r, "T3 exit screenshot"):
            code = inst.exit()
            r.check(code == 0, f"T3 lws exit code {code}, expected 0")

            def written() -> bool:
                if not inst.exit_screenshot.exists():
                    return False
                try:
                    with Image.open(inst.exit_screenshot) as image:
                        image.load()
                    return True
                except Exception:  # noqa: BLE001
                    return False

            wait_until("T3 exit screenshot", written, timeout=8.0)
            image = load_image(inst.exit_screenshot)
            check_size(r, image, 1080, 570, "T3 exit screenshot")
            r.color(image, 10, 10, BG, "T3 exit screenshot background", tol=2)
            check_icon(r, image, 1080, 570, 0, 0, "ff00ff", "ff00ff",
                       "T3 exit solid icon")
            check_icon(r, image, 1080, 570, 1, 0, "ffffff", "00c853",
                       "T3 exit pattern icon")
    finally:
        inst.stop()


# --- T5: touch scrolling, auto-scroll, touch tap, wheel --------------------

def run_scroll_group(ctx: TestContext, r: Runner) -> None:
    inst = LwsInstance(ctx, "scroll", "1080x300", exit_screenshot="t5-exit.png")
    try:
        inst.start()
        with section(r, "T5 touch swipe scroll, selection auto-scroll, touch tap"):
            # 1080x300: header 150, one 150 px row visible, two rows of content.
            # Open oldest to newest so MRU is [Fox,Hat,Yak,Zed,Ant,Dog].
            entries = [
                ("Dog", "8c564b"),
                ("Ant", "9467bd"),
                ("Zed", "ff7f0e"),
                ("Yak", "1f77b4"),
                ("Hat", "2ca02c"),
                ("Fox", "d62728"),
            ]
            for title, color in entries:
                inst.spawn(f"t5-{title.lower()}", title, color)
            wait_status(inst, "T5 six windows mapped", overview=0, tasks=6,
                        active=0, selected=-1)
            check_list(r, inst, ["Fox", "Hat", "Yak", "Zed", "Ant", "Dog"],
                       "T5 MRU order")
            inst.ctl.key("ctrl+end")
            wait_status(inst, "T5 enter overview", overview=1, tasks=6,
                        active=0, selected=0, scroll=0)

            # Before scrolling, row 0 shows F,H,Y,Z and row 1 is below the fold.
            image = inst.shot("t5-overview-top")
            check_size(r, image, 1080, 300, "T5 top")
            r.color(image, 10, 10, BG, "T5 top background", tol=2)
            for x, y in [(500, 1), (500, 299), (1, 200), (1078, 200)]:
                r.color(image, x, y, RULE, f"T5 top border ({x},{y})", tol=6)
            r.color(image, 500, 150, RULE, "T5 top header divider", tol=6)
            for x in (270, 540, 810):
                r.color(image, x, 220, RULE, f"T5 top vertical rule x={x}",
                        tol=6)
            check_clock_date(r, image, "T5 top")
            for index, letter in [(0, "F"), (1, "H"), (2, "Y"), (3, "Z")]:
                check_fallback_circle(r, image, 1080, 300, index, 0, letter,
                                      f"T5 top cell {index}")
                check_cell_text(r, image, 1080, 300, index, 0,
                                f"T5 top cell {index} text")
            check_selected_cell(r, image, 1080, 300, 0, 0, "T5 top selection")
            for index in (1, 2, 3):
                check_unselected_cell(r, image, 1080, 300, index, 0,
                                      f"T5 top unselected cell {index}")

            # Touch drag up (two swipes, both inside the grid) scrolls to the
            # 150 px clamp; row 1 (Ant/Dog) replaces row 0 at the same pixels.
            inst.ctl.swipe(500, 290, 500, 160, 8, 25)
            wait_status(inst, "T5 first touch swipe scrolls", scroll_gt=0,
                        selected=0)
            inst.ctl.swipe(500, 290, 500, 190, 6, 25)
            wait_status(inst, "T5 swipe clamps at max scroll", scroll=150,
                        selected=0, overview=1)
            image = inst.shot("t5-overview-scrolled")
            check_size(r, image, 1080, 300, "T5 scrolled")
            for index, letter in [(4, "A"), (5, "D")]:
                check_fallback_circle(r, image, 1080, 300, index, 150, letter,
                                      f"T5 scrolled cell {index}")
                check_cell_text(r, image, 1080, 300, index, 150,
                                f"T5 scrolled cell {index} text")
            for index in (6, 7):
                check_empty_cell(r, image, 1080, 300, index, 150,
                                 f"T5 scrolled empty cell {index}")
            for index in (4, 5):
                check_unselected_cell(r, image, 1080, 300, index, 150,
                                      f"T5 scrolled unselected cell {index}")
            r.check(not colors_close(pixel(image, 135, 205), parse_hex("9b59b6"), 20),
                    "T5 scrolled grid still shows row-0 Fox (purple) at (135,205)")

            # Arrow down from 0 selects 4 and auto-scrolls row 1 fully in.
            inst.ctl.key("down")
            wait_status(inst, "T5 down selects 4 and auto-scrolls", selected=4,
                        scroll=150, overview=1)
            image = inst.shot("t5-selected-row1")
            check_selected_cell(r, image, 1080, 300, 4, 150,
                                "T5 auto-scrolled selected cell 4")
            check_unselected_cell(r, image, 1080, 300, 5, 150,
                                  "T5 unselected cell 5")
            check_fallback_circle(r, image, 1080, 300, 4, 150, "A",
                                  "T5 selected row cell 4")
            check_fallback_circle(r, image, 1080, 300, 5, 150, "D",
                                  "T5 selected row cell 5")
            for index in (6, 7):
                check_empty_cell(r, image, 1080, 300, index, 150,
                                 f"T5 auto-scrolled empty cell {index}")

            # Down again clamps at 4 (no row 2). Up returns to 0 and scrolls
            # back to 0.
            inst.ctl.key("down")
            time.sleep(0.06)
            check_status(r, inst, "T5 down clamps on last row", selected=4,
                         scroll=150)
            inst.ctl.key("up")
            wait_status(inst, "T5 up selects 0 and scrolls back", selected=0,
                        scroll=0, overview=1)
            image = inst.shot("t5-overview-back-top")
            check_selected_cell(r, image, 1080, 300, 0, 0,
                                "T5 selection back at cell 0")
            check_fallback_circle(r, image, 1080, 300, 0, 0, "F",
                                  "T5 row 0 visible again")
            check_fallback_circle(r, image, 1080, 300, 3, 0, "Z",
                                  "T5 row 0 last cell visible again")

            # Esc leaves; Fox (active index 0) is shown fullscreen.
            inst.ctl.key("esc")
            wait_status(inst, "T5 Esc leaves overview", overview=0, tasks=6,
                        active=0, selected=-1)
            check_list(r, inst, ["Fox", "Hat", "Yak", "Zed", "Ant", "Dog"],
                       "T5 MRU after Esc")
            image = inst.shot("t5-desktop-fox")
            check_size(r, image, 1080, 300, "T5 desktop Fox")
            for x, y in [(540, 150), (100, 100), (900, 250)]:
                r.color(image, x, y, "d62728",
                        f"T5 desktop Fox red at ({x},{y})")

            # Touch tap a cell: tap (405,220) in cell 1 (Hat) and it activates.
            inst.ctl.key("ctrl+end")
            wait_status(inst, "T5 overview for touch tap", overview=1,
                        selected=0, scroll=0)
            inst.ctl.touch_down(405, 220)
            time.sleep(0.05)
            inst.ctl.touch_up()
            wait_status(inst, "T5 touch tap enters Hat", overview=0, tasks=6,
                        active=0, selected=-1)
            check_list(r, inst, ["Hat", "Fox", "Yak", "Zed", "Ant", "Dog"],
                       "T5 MRU after touch tap")
            image = inst.shot("t5-desktop-hat-tap")
            for x, y in [(540, 150), (100, 100), (900, 250)]:
                r.color(image, x, y, "2ca02c",
                        f"T5 desktop Hat green after touch tap at ({x},{y})")

            # Mouse wheel: control scroll N moves 60*N px at 1080, clamped.
            inst.ctl.key("ctrl+end")
            wait_status(inst, "T5 overview for wheel", overview=1, selected=0,
                        scroll=0)
            inst.ctl.scroll(2)
            wait_status(inst, "T5 wheel scrolls", scroll_gt=0, overview=1)
            inst.ctl.key("esc")
            wait_status(inst, "T5 Esc after wheel", overview=0, tasks=6,
                        active=0, selected=-1)
            check_list(r, inst, ["Hat", "Fox", "Yak", "Zed", "Ant", "Dog"],
                       "T5 MRU after wheel test")
            image = inst.shot("t5-desktop-after-wheel")
            for x, y in [(540, 150), (100, 100), (900, 250)]:
                r.color(image, x, y, "2ca02c",
                        f"T5 desktop still Hat green after wheel at ({x},{y})")

        with section(r, "T5 exit screenshot"):
            code = inst.exit()
            r.check(code == 0, f"T5 lws exit code {code}, expected 0")

            def written() -> bool:
                if not inst.exit_screenshot.exists():
                    return False
                try:
                    with Image.open(inst.exit_screenshot) as image:
                        image.load()
                    return True
                except Exception:  # noqa: BLE001
                    return False

            wait_until("T5 exit screenshot", written, timeout=8.0)
            image = load_image(inst.exit_screenshot)
            check_size(r, image, 1080, 300, "T5 exit screenshot")
            r.color(image, 540, 150, "2ca02c",
                    "T5 exit screenshot shows desktop Hat green")
    finally:
        inst.stop()


# --- main group -------------------------------------------------------------

def run_main_group(ctx: TestContext, r: Runner) -> None:
    inst = LwsInstance(ctx, "main", "1080x570", exit_screenshot="t7-exit.png")
    foot = hmcl = None
    try:
        inst.start()
        test_t1_empty(inst, r)
        foot, hmcl, yuanshen = test_t2_mru(inst, r)
        test_t4_close(inst, r, foot, hmcl, yuanshen)
        test_t6_clock(inst, r)
        test_t7_exit(inst, r)
    except Exception as exc:  # noqa: BLE001 - keep independent groups running
        r.failures.append(f"main group aborted: {type(exc).__name__}: {exc}")
        print(f"FAIL main group aborted: {type(exc).__name__}: {exc}")
    finally:
        inst.stop()


# --- entry point ------------------------------------------------------------

def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Lws integration test suite")
    parser.add_argument("--mode", choices=("host", "qemu"), required=True)
    parser.add_argument("--lws", required=True, help="path to the lws binary")
    parser.add_argument("--client", required=True,
                        help="path to the host test-window binary")
    parser.add_argument("--qemu", default="qemu-aarch64-static")
    parser.add_argument("--root", default=str(ROOT))
    parser.add_argument("--out", required=True)
    parser.add_argument("--runtime-dir", required=True)
    ns = parser.parse_args(argv)

    if Image is None:
        print("error: Pillow is required (apt install python3-pil); "
              "screenshots cannot be checked", file=sys.stderr)
        return 2
    lws_bin = Path(ns.lws).resolve()
    client_bin = Path(ns.client).resolve()
    root = Path(ns.root).resolve()
    out_dir = Path(ns.out).resolve()
    runtime_root = Path(ns.runtime_dir).resolve()
    if not lws_bin.is_file():
        print(f"error: lws binary not found: {lws_bin}", file=sys.stderr)
        return 2
    if not client_bin.is_file():
        print(f"error: test-window binary not found: {client_bin} "
              f"(run 'make test-client' first)", file=sys.stderr)
        return 2
    if any(ch.isspace() for ch in str(runtime_root)):
        print(f"error: runtime directory must not contain whitespace: "
              f"{runtime_root}", file=sys.stderr)
        return 2
    qemu = ns.qemu
    if ns.mode == "qemu":
        resolved = shutil.which(qemu)
        if resolved is None and Path(qemu).is_file():
            resolved = str(Path(qemu).resolve())
        if resolved is None:
            print(f"error: qemu wrapper {qemu!r} not found; install "
                  f"qemu-user-static", file=sys.stderr)
            return 2
        qemu = resolved
    out_dir.mkdir(parents=True, exist_ok=True)
    runtime_root.mkdir(parents=True, exist_ok=True)
    os.chmod(runtime_root, 0o700)
    ctx = TestContext(ns.mode, lws_bin, client_bin, qemu, root, out_dir,
                      runtime_root)
    print(f"Lws tests: mode={ns.mode} lws={lws_bin} client={client_bin}")
    print(f"  screenshots/logs: {out_dir}")

    r = Runner()
    try:
        run_main_group(ctx, r)
    except Exception as exc:  # noqa: BLE001
        r.failures.append(f"main group aborted: {type(exc).__name__}: {exc}")
        print(f"FAIL main group aborted: {type(exc).__name__}: {exc}")
    try:
        run_icons_group(ctx, r)
    except Exception as exc:  # noqa: BLE001
        r.failures.append(f"icons group aborted: {type(exc).__name__}: {exc}")
        print(f"FAIL icons group aborted: {type(exc).__name__}: {exc}")
    try:
        run_scroll_group(ctx, r)
    except Exception as exc:  # noqa: BLE001
        r.failures.append(f"scroll group aborted: {type(exc).__name__}: {exc}")
        print(f"FAIL scroll group aborted: {type(exc).__name__}: {exc}")

    print()
    if r.failures:
        print(f"FAILED: {len(r.failures)} failure(s) out of {r.checks} checks")
        for failure in r.failures:
            print(f"  - {failure}")
        return 1
    print(f"ALL TESTS PASSED ({r.checks} checks)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
