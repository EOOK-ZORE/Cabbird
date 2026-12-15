# -*- coding: utf-8 -*-
"""Kibo 星结卡制作脚本（图像识别版）

流程：
  按 X 打开制作界面
  → 在左侧找到「精美的星结卡」（靠右侧材料里的石头图标区分「精美」和「奇特」）
  → 点 MAX
  → 点「开始生产」4 次，每次间隔 2 秒
  → ESC 退出

用法：
  python craft_bot.py                 # 回车开始一次
  python craft_bot.py --probe         # 只识别不点击
  python craft_bot.py --once --result result.txt   # 供 Kibo 调用
"""

from __future__ import annotations

import argparse
import ctypes
import ctypes.wintypes as wt
import os
import sys
import time
from pathlib import Path

try:
    ctypes.windll.shcore.SetProcessDpiAwareness(2)
except Exception:
    pass

import cv2
import mss
import numpy as np
import pyautogui

pyautogui.FAILSAFE = True
pyautogui.PAUSE = 0.05

BASE = Path(__file__).resolve().parent
TEMPLATE_DIR = BASE / "templates"
REF_W, REF_H = 1920, 1080
DEBUG = False

WINDOW_TITLE = "AzurPromilia"
START_DELAY = 0.0
TARGET_PID = 0
user32 = ctypes.windll.user32

# 模板的原图是 1699x990 的截图，统一放大到 1920x1080 坐标系
SRC_W, SRC_H = 1699, 990
SX, SY = REF_W / SRC_W, REF_H / SRC_H

ROIS = {
    "start": (1200, 860, 1880, 1010),
    "max": (1620, 760, 1880, 920),
    "stone": (1380, 390, 1720, 590),
    "card": (350, 450, 1000, 850),
    "close": (1750, 0, 1920, 140),
}

THRESHOLDS = {
    "start": 0.88,
    "max": 0.90,
    "stone": 0.86,
    "card": 0.80,
    "close": 0.80,
}

SCALES = (0.90, 0.95, 1.00, 1.05, 1.10, 1.15, 1.20)


# ---------------------------------------------------------------- window ----

def find_window(title_part: str = WINDOW_TITLE):
    found = []

    @ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)
    def callback(hwnd, _):
        if TARGET_PID:
            pid = wt.DWORD()
            user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
            if pid.value != TARGET_PID:
                return True
        if not user32.IsWindowVisible(hwnd):
            return True
        window_class = ctypes.create_unicode_buffer(256)
        if not user32.GetClassNameW(hwnd, window_class, len(window_class)) or window_class.value != "UnityWndClass":
            return True
        rect = wt.RECT()
        if not user32.GetClientRect(hwnd, ctypes.byref(rect)) or rect.right <= 0 or rect.bottom <= 0:
            return True
        if TARGET_PID:
            found.append((rect.right * rect.bottom, hwnd))
            return True
        length = user32.GetWindowTextLengthW(hwnd)
        if length:
            buffer = ctypes.create_unicode_buffer(length + 1)
            user32.GetWindowTextW(hwnd, buffer, length + 1)
            if title_part.lower() in buffer.value.lower():
                found.append((rect.right * rect.bottom, hwnd))
        return True

    user32.EnumWindows(callback, 0)
    return max(found)[1] if found else None


def client_geometry(hwnd):
    rect = wt.RECT()
    if not user32.GetClientRect(hwnd, ctypes.byref(rect)):
        raise RuntimeError("GetClientRect failed")
    point = wt.POINT(0, 0)
    user32.ClientToScreen(hwnd, ctypes.byref(point))
    return point.x, point.y, rect.right, rect.bottom


def activate(hwnd):
    try:
        foreground = user32.GetForegroundWindow()
        foreground_thread = user32.GetWindowThreadProcessId(foreground, None)
        target_thread = user32.GetWindowThreadProcessId(hwnd, None)
        if foreground_thread and target_thread and foreground_thread != target_thread:
            user32.AttachThreadInput(foreground_thread, target_thread, True)
        user32.ShowWindow(hwnd, 9)
        user32.BringWindowToTop(hwnd)
        user32.SetForegroundWindow(hwnd)
        if foreground_thread and target_thread and foreground_thread != target_thread:
            user32.AttachThreadInput(foreground_thread, target_thread, False)
    except Exception:
        pass
    time.sleep(0.3)


def ensure_foreground():
    hwnd = find_window()
    if not hwnd or user32.GetForegroundWindow() != hwnd:
        raise RuntimeError("Game window lost focus; stopping input")


def click_title_bar(hwnd):
    ensure_foreground()
    rect = wt.RECT()
    if not user32.GetWindowRect(hwnd, ctypes.byref(rect)):
        return
    pyautogui.click((rect.left + rect.right) // 2, rect.top + 12)
    time.sleep(0.2)


# --------------------------------------------------------------- capture ----

_screen = mss.mss()


def grab_client():
    hwnd = find_window()
    if not hwnd:
        raise RuntimeError("找不到游戏窗口（标题包含 AzurPromilia）")
    x, y, w, h = client_geometry(hwnd)
    shot = np.array(_screen.grab({"left": x, "top": y, "width": w, "height": h}))
    frame = cv2.cvtColor(shot, cv2.COLOR_BGRA2BGR)
    if (w, h) != (REF_W, REF_H):
        frame = cv2.resize(frame, (REF_W, REF_H), interpolation=cv2.INTER_AREA)
    return hwnd, x, y, w, h, frame


def load_template(name: str):
    path = TEMPLATE_DIR / f"{name}.png"
    image = cv2.imdecode(np.fromfile(str(path), dtype=np.uint8), cv2.IMREAD_COLOR)
    if image is None:
        raise RuntimeError(f"模板缺失: {path}")
    return cv2.resize(image, (max(1, int(image.shape[1] * SX)), max(1, int(image.shape[0] * SY))),
                      interpolation=cv2.INTER_LINEAR)


_templates: dict[str, np.ndarray] = {}


def template(name: str):
    if name not in _templates:
        _templates[name] = load_template(name)
    return _templates[name]


def locate(frame, name: str, threshold: float | None = None, all_matches: bool = False):
    base = template(name)
    x1, y1, x2, y2 = ROIS.get(name, (0, 0, REF_W, REF_H))
    roi = frame[y1:y2, x1:x2]
    best = (None, 0.0)
    results = []
    for scale in SCALES:
        width = int(base.shape[1] * scale)
        height = int(base.shape[0] * scale)
        if width < 8 or height < 8 or width > roi.shape[1] or height > roi.shape[0]:
            continue
        scaled = cv2.resize(base, (width, height), interpolation=cv2.INTER_LINEAR)
        res = cv2.matchTemplate(roi, scaled, cv2.TM_CCOEFF_NORMED)
        _, score, _, location = cv2.minMaxLoc(res)
        if score > best[1]:
            best = ((x1 + location[0], y1 + location[1], x1 + location[0] + width, y1 + location[1] + height),
                    float(score))
        if all_matches and score >= 0.6:
            ys, xs = np.where(res >= 0.65)
            for yy, xx in zip(ys, xs):
                results.append(((x1 + int(xx), y1 + int(yy), x1 + int(xx) + width, y1 + int(yy) + height),
                                float(res[yy, xx]), scale))
    if all_matches:
        results.sort(key=lambda item: item[1], reverse=True)
        picked = []
        for box, score, scale in results:
            cx, cy = (box[0] + box[2]) / 2, (box[1] + box[3]) / 2
            keep = True
            for p in picked:
                if abs(cx - (p[0] + p[2]) / 2) < 50 and abs(cy - (p[1] + p[3]) / 2) < 50:
                    keep = False
                    break
            if keep:
                picked.append(box)
            if len(picked) >= 8:
                break
        return picked, best[1]
    if best[0] is None or best[1] < (threshold if threshold is not None else THRESHOLDS.get(name, 0.9)):
        return None, best[1]
    return best[0], best[1]


def find_dark_pill(frame):
    """在右下角找深色长条按钮（开始生产）；不依赖文字，国服/日服通用。"""
    x1, y1, x2, y2 = 1150, 850, 1900, 1020
    roi = frame[y1:y2, x1:x2]
    b, g, r = roi[:, :, 0].astype(np.int16), roi[:, :, 1].astype(np.int16), roi[:, :, 2].astype(np.int16)
    mask = ((r < 95) & (g < 95) & (b < 95)).astype(np.uint8) * 255
    mask = cv2.morphologyEx(mask, cv2.MORPH_CLOSE, np.ones((9, 9), np.uint8))
    contours, _ = cv2.findContours(mask, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
    best = None
    for contour in contours:
        bx, by, bw, bh = cv2.boundingRect(contour)
        if bw > 300 and 40 < bh < 130:
            if best is None or bw * bh > (best[2] - best[0]) * (best[3] - best[1]):
                best = (x1 + bx, y1 + by, x1 + bx + bw, y1 + by + bh)
    return best


def craft_ui_visible() -> bool:
    """只在制作界面里成立：用「开始生产」模板判断，避免大世界右下角被误判。"""
    try:
        _, _, _, _, _, frame = grab_client()
    except Exception:
        return True
    box, _ = locate(frame, "max")
    return box is not None


def wait_for_start(timeout: float, poll: float = 0.25):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            hwnd, ox, oy, cw, ch, frame = grab_client()
        except Exception:
            time.sleep(poll)
            continue
        box, score = locate(frame, "start")
        if box:
            return box, score, (ox, oy, cw, ch)
        pill = find_dark_pill(frame)
        if pill:
            return pill, 0.0, (ox, oy, cw, ch)
        time.sleep(poll)
    return None, 0.0, None


def wait_for(name: str, timeout: float, threshold: float | None = None, poll: float = 0.25):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            hwnd, ox, oy, cw, ch, frame = grab_client()
        except Exception:
            time.sleep(poll)
            continue
        box, score = locate(frame, name, threshold)
        if box:
            return box, score, (ox, oy, cw, ch)
        time.sleep(poll)
    return None, 0.0, None


def click_box(box, origin_x, origin_y, client_w, client_h):
    ensure_foreground()
    cx = origin_x + (box[0] + box[2]) / 2 * client_w / REF_W
    cy = origin_y + (box[1] + box[3]) / 2 * client_h / REF_H
    pyautogui.moveTo(cx, cy, duration=0.1)
    pyautogui.mouseDown()
    time.sleep(0.06)
    pyautogui.mouseUp()
    time.sleep(0.15)


def click_fraction(fx: float, fy: float):
    ensure_foreground()
    _, ox, oy, cw, ch, _ = grab_client()
    pyautogui.moveTo(ox + cw * fx, oy + ch * fy, duration=0.1)
    pyautogui.mouseDown()
    time.sleep(0.06)
    pyautogui.mouseUp()
    time.sleep(0.15)


def press_game_key(key: str):
    ensure_foreground()
    pyautogui.keyDown(key)
    time.sleep(0.12)
    pyautogui.keyUp(key)


def press_scancode(scancode: int):
    ensure_foreground()
    user32.keybd_event(0, scancode, 0x0008, 0)
    time.sleep(0.12)
    user32.keybd_event(0, scancode, 0x0008 | 0x0002, 0)


class KEYBDINPUT(ctypes.Structure):
    _fields_ = [("wVk", wt.WORD), ("wScan", wt.WORD), ("dwFlags", wt.DWORD),
                ("time", wt.DWORD), ("dwExtraInfo", ctypes.c_size_t)]


class MOUSEINPUT(ctypes.Structure):
    _fields_ = [("dx", wt.LONG), ("dy", wt.LONG), ("mouseData", wt.DWORD),
                ("dwFlags", wt.DWORD), ("time", wt.DWORD), ("dwExtraInfo", ctypes.c_size_t)]


class HARDWAREINPUT(ctypes.Structure):
    _fields_ = [("uMsg", wt.DWORD), ("wParamL", wt.WORD), ("wParamH", wt.WORD)]


class INPUTUNION(ctypes.Union):
    _fields_ = [("ki", KEYBDINPUT), ("mi", MOUSEINPUT), ("hi", HARDWAREINPUT)]


class INPUT(ctypes.Structure):
    _anonymous_ = ("u",)
    _fields_ = [("type", wt.DWORD), ("u", INPUTUNION)]


def send_scancode(scancode: int):
    ensure_foreground()
    for flags in (0x0008, 0x0008 | 0x0002):
        event = INPUT(type=1, ki=KEYBDINPUT(0, scancode, flags, 0, 0))
        if user32.SendInput(1, ctypes.byref(event), ctypes.sizeof(INPUT)) != 1:
            raise ctypes.WinError()
        time.sleep(0.12)


def log(message: str):
    print(f"[{time.strftime('%H:%M:%S')}] {message}", flush=True)


def save_frame(label: str):
    try:
        _, _, _, _, _, frame = grab_client()
        target = BASE / "steps"
        target.mkdir(exist_ok=True)
        cv2.imencode(".png", frame)[1].tofile(str(target / f"{label}.png"))
        log(f"调试截图 {target / (label + '.png')}")
    except Exception:
        pass


# ----------------------------------------------------------------- flow ----

def open_craft_ui():
    box, score, geo = wait_for_start(2.0)
    if box:
        return geo
    attempts = [
        ("VK x", lambda: press_game_key("x")),
        ("扫描码 x", lambda: press_scancode(0x2D)),
        ("SendInput 扫描码 x", lambda: send_scancode(0x2D)),
        ("点空白后扫描码 x", lambda: (click_fraction(0.5, 0.82), time.sleep(0.4), press_scancode(0x2D))),
        ("点空白后 VK x", lambda: (click_fraction(0.5, 0.82), time.sleep(0.4), press_game_key("x"))),
    ]
    for name, action in attempts:
        log(f"尝试打开制作界面：{name}")
        action()
        box, score, geo = wait_for_start(3.5)
        if box:
            log(f"{name} 打开成功")
            return geo
    raise RuntimeError("没有打开制作界面（可按 X 后重试）")


def select_fine_card():
    hwnd, ox, oy, cw, ch, frame = grab_client()
    stone, score = locate(frame, "stone", 0.85)
    if stone:
        log(f"当前已经是「精美的星结卡」（石头材料 {score:.3f}）")
        return True
    boxes, best = locate(frame, "card", all_matches=True)
    boxes.sort(key=lambda b: b[0], reverse=True)
    log(f"找到 {len(boxes)} 个星结卡图标（最高分 {best:.3f}）")
    for index, box in enumerate(boxes):
        click_box(box, ox, oy, cw, ch)
        time.sleep(0.9)
        _, _, _, _, _, frame = grab_client()
        stone, score = locate(frame, "stone", 0.85)
        log(f"第 {index + 1} 张卡：石头材料 {'有' if stone else '无'}（{score:.3f}）")
        if stone:
            return True
    return False


def run_once(auto_mode: bool = False) -> bool:
    if START_DELAY > 0:
        log(f"等待 {START_DELAY:.1f} 秒后开始（请关掉脚本窗口）")
        time.sleep(START_DELAY)
    hwnd = find_window()
    if not hwnd:
        log("找不到游戏窗口")
        return False
    activate(hwnd)
    log(f"窗口 {hwnd} 前台={user32.GetForegroundWindow() == hwnd}")
    if user32.GetForegroundWindow() != hwnd:
        log("无法激活游戏窗口，中止")
        return False
    log("开始制作星结卡")

    try:
        open_craft_ui()

        if not select_fine_card():
            press_game_key("esc")
            time.sleep(1.0)
            open_craft_ui()
            if not select_fine_card():
                raise RuntimeError("没有找到「精美的星结卡」（右侧没有石头材料）")

        box, score, geo = wait_for("max", 3.0)
        if not box:
            raise RuntimeError("没有找到 MAX 按钮")
        ox, oy, cw, ch = geo
        click_box(box, ox, oy, cw, ch)
        log("点击 MAX")
        time.sleep(0.5)

        for index in range(4):
            box, score, geo = wait_for_start(3.0)
            if not box:
                raise RuntimeError(f"第 {index + 1} 次没有找到「开始生产」")
            ox, oy, cw, ch = geo
            click_box(box, ox, oy, cw, ch)
            log(f"点击 开始生产（{index + 1}/4）")
            time.sleep(2.0)

        # 第四次点完就可以直接 ESC，制作会在后台继续
        time.sleep(0.8)
        for attempt in range(4):
            if not craft_ui_visible():
                break
            hwnd, ox, oy, cw, ch, frame = grab_client()
            box, score = locate(frame, "close", 0.80)
            if box:
                log(f"点击右上角关闭制作界面（{attempt + 1}/4）")
                click_box(box, ox, oy, cw, ch)
            else:
                log(f"按 ESC 退出制作界面（{attempt + 1}/4）")
                press_game_key("esc")
            time.sleep(1.0)
        if craft_ui_visible():
            log("仍在制作界面，退出失败")
            if DEBUG:
                save_frame("exit_fail")
            return False
        log("完成")
        return True

    except Exception as error:  # noqa: BLE001
        if DEBUG:
            save_frame("error")
        log(f"中止：{error}")
        return False


def probe():
    hwnd = find_window()
    if not hwnd:
        log("找不到游戏窗口")
        return
    activate(hwnd)
    _, ox, oy, cw, ch, frame = grab_client()
    log(f"客户区 {cw}x{ch}")
    for name in THRESHOLDS:
        if name == "card":
            boxes, best = locate(frame, name, all_matches=True)
            log(f"card 找到 {len(boxes)} 个，最高分 {best:.3f}")
            for box in boxes[:5]:
                log(f"  {box}")
        else:
            box, score = locate(frame, name)
            log(f"{'OK' if box else 'no':2s} {name:8s} score={score:.3f} box={box}")
    cv2.imencode(".png", frame)[1].tofile(str(BASE / "debug_screen.png"))
    log(f"截图已保存 {BASE / 'debug_screen.png'}")


def main():
    global DEBUG
    parser = argparse.ArgumentParser()
    parser.add_argument("--probe", action="store_true", help="只识别不点击")
    parser.add_argument("--once", action="store_true", help="非交互执行一次（供 Kibo 调用）")
    parser.add_argument("--delay", type=float, default=0.0, help="启动前等待秒数")
    parser.add_argument("--pid", type=int, default=0, help="只激活该进程的游戏窗口")
    parser.add_argument("--result", metavar="PATH", help="把执行结果写入这个文件")
    parser.add_argument("--debug", action="store_true", help="失败时保存截图")
    args = parser.parse_args()
    global START_DELAY, TARGET_PID
    START_DELAY = max(0.0, min(30.0, args.delay))
    TARGET_PID = args.pid
    DEBUG = args.debug

    if args.probe:
        probe()
    elif args.once or args.result:
        ok = run_once()
        if args.result:
            Path(args.result).write_text("ok" if ok else "fail", encoding="utf-8")
        sys.exit(0 if ok else 1)
    else:
        input("把游戏切到前台，按回车开始…")
        run_once()


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("已停止")
