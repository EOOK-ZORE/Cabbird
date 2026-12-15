# -*- coding: utf-8 -*-
"""Kibo 奇波放生脚本（图像识别版）

流程（全部基于模板匹配，识别不到就中止，不会盲点）：
  奇波小屋 → 放生 → 快速选择 → 重置 → 所有小屋 → 勾选资质 → 确认
  → 确认放生 → 二次确认 → ESC 退出

用法：
  python release_bot.py                 # 回车开始一次
  python release_bot.py --probe         # 只识别不点击，检查模板是否匹配
  python release_bot.py --auto-log "..\\dist\\Kibo\\logs\\kibo.log"
                                        # 监听日志，出现“仓库可能已满”自动放生

注意：
  - 游戏窗口标题包含 AzurPromilia；脚本会把它切到前台。
  - 需要游戏以 16:9 运行（任意分辨率均可，脚本会归一到 1920x1080 再匹配）。
  - 如果游戏以管理员权限运行，本脚本也要用管理员权限启动，否则点击无效。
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

# 要放生的资质（默认：天赋平平 + 略有才能）
TALENTS = ["t1", "t2"]

# 参考分辨率(1920x1080)下的搜索区域 (x1, y1, x2, y2)，用于排除误匹配
ROIS = {
    "release": (730, 950, 960, 1060),
    "quickselect": (500, 980, 950, 1075),
    "reset": (990, 830, 1290, 920),
    "allhouse_off": (1400, 350, 1510, 430),
    "t1": (890, 505, 975, 580),
    "t2": (1400, 505, 1490, 580),
    "t3": (890, 575, 975, 650),
    "t4": (1400, 575, 1490, 650),
    "t5": (890, 640, 975, 715),
    "confirm_quick": (1250, 830, 1370, 915),
    "confirm_final": (1260, 835, 1370, 920),
}

# 每个模板的最低匹配分数
THRESHOLDS = {
    "release": 0.90,
    "quickselect": 0.90,
    "reset": 0.90,
    "allhouse_off": 0.90,
    "t1": 0.90,
    "t2": 0.90,
    "t3": 0.90,
    "t4": 0.90,
    "t5": 0.90,
    "confirm_quick": 0.90,
    "confirm_final": 0.90,
}

# 模板只截了按钮左侧图标，点击时往右偏到按钮中心（图标本身可能不接收点击）
CLICK_OFFSETS = {
    "release": (58, 0),
    "quickselect": (98, 0),
    "reset": (80, 0),
    "confirm_quick": (118, 0),
    "confirm_final": (107, 0),
}

WINDOW_TITLE = "AzurPromilia"
START_DELAY = 0.0
TARGET_PID = 0
DEBUG = False
user32 = ctypes.windll.user32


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


def window_title(hwnd) -> str:
    length = user32.GetWindowTextLengthW(hwnd)
    buffer = ctypes.create_unicode_buffer(length + 1)
    user32.GetWindowTextW(hwnd, buffer, length + 1)
    return buffer.value


def activate(hwnd):
    """把游戏窗口切到前台；SetForegroundWindow 失败时用 AttachThreadInput 绕过前台锁。"""
    try:
        if user32.GetForegroundWindow() == hwnd:
            return True
        foreground = user32.GetForegroundWindow()
        foreground_thread = user32.GetWindowThreadProcessId(foreground, None)
        target_thread = user32.GetWindowThreadProcessId(hwnd, None)
        if foreground_thread and target_thread and foreground_thread != target_thread:
            user32.AttachThreadInput(foreground_thread, target_thread, True)
        user32.ShowWindow(hwnd, 9)  # SW_RESTORE
        user32.BringWindowToTop(hwnd)
        user32.SetForegroundWindow(hwnd)
        if foreground_thread and target_thread and foreground_thread != target_thread:
            user32.AttachThreadInput(foreground_thread, target_thread, False)
    except Exception:
        pass
    time.sleep(0.3)
    return user32.GetForegroundWindow() == hwnd


def ensure_foreground():
    hwnd = find_window()
    if not hwnd or user32.GetForegroundWindow() != hwnd:
        raise RuntimeError("Game window lost focus; stopping input")


def click_title_bar(hwnd):
    """点一下标题栏，确保键盘输入进的是游戏窗口。"""
    ensure_foreground()
    rect = wt.RECT()
    if not user32.GetWindowRect(hwnd, ctypes.byref(rect)):
        return
    x = (rect.left + rect.right) // 2
    y = rect.top + 12
    pyautogui.click(x, y)
    time.sleep(0.2)


def press_game_key(key: str):
    ensure_foreground()
    pyautogui.keyDown(key)
    time.sleep(0.12)
    pyautogui.keyUp(key)


def press_scancode(scancode: int):
    """用 keybd_event 直接发扫描码，绕开部分游戏对虚拟键的过滤。"""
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
    """SendInput + 扫描码。"""
    ensure_foreground()
    for flags in (0x0008, 0x0008 | 0x0002):
        event = INPUT(type=1, ki=KEYBDINPUT(0, scancode, flags, 0, 0))
        if user32.SendInput(1, ctypes.byref(event), ctypes.sizeof(INPUT)) != 1:
            raise ctypes.WinError()
        time.sleep(0.12)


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
    return image


_templates: dict[str, np.ndarray] = {}


def template(name: str):
    if name not in _templates:
        _templates[name] = load_template(name)
    return _templates[name]


def region(name: str):
    x1, y1, x2, y2 = ROIS.get(name, (0, 0, REF_W, REF_H))
    return max(0, x1), max(0, y1), min(REF_W, x2), min(REF_H, y2)


def locate(frame, name: str, threshold: float | None = None):
    tpl = template(name)
    x1, y1, x2, y2 = region(name)
    roi = frame[y1:y2, x1:x2]
    if roi.shape[0] < tpl.shape[0] or roi.shape[1] < tpl.shape[1]:
        return None, 0.0
    result = cv2.matchTemplate(roi, tpl, cv2.TM_CCOEFF_NORMED)
    _, score, _, location = cv2.minMaxLoc(result)
    if score < (threshold if threshold is not None else THRESHOLDS.get(name, 0.92)):
        return None, float(score)
    box = (x1 + location[0], y1 + location[1],
           x1 + location[0] + tpl.shape[1], y1 + location[1] + tpl.shape[0])
    return box, float(score)


def locate_free(frame):
    """识别右下角黄色的「确认放生」按钮（选中数量 > 0 时是亮黄色）。"""
    x1, y1, x2, y2 = 1250, 940, 1915, 1080
    roi = frame[y1:y2, x1:x2].astype(np.int16)
    b, g, r = roi[:, :, 0], roi[:, :, 1], roi[:, :, 2]
    mask = ((r > 150) & (g > 120) & (b < 170) & ((r - b) > 25)).astype(np.uint8) * 255
    mask = cv2.morphologyEx(mask, cv2.MORPH_CLOSE, np.ones((7, 7), np.uint8))
    contours, _ = cv2.findContours(mask, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
    for contour in contours:
        bx, by, bw, bh = cv2.boundingRect(contour)
        if bw > 200 and 30 < bh < 110:
            return (x1 + bx, y1 + by, x1 + bx + bw, y1 + by + bh)
    return None


def wait_for_free(timeout: float, poll: float = 0.25):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            hwnd, ox, oy, cw, ch, frame = grab_client()
        except Exception:
            time.sleep(poll)
            continue
        box = locate_free(frame)
        if box:
            return box, (ox, oy, cw, ch)
        time.sleep(poll)
    return None, None


CATCH_TOGGLE_KEY = None


def toggle_catch():
    if not CATCH_TOGGLE_KEY:
        return
    ensure_foreground()
    pyautogui.press(CATCH_TOGGLE_KEY)
    time.sleep(0.6)


def click_fraction(fx: float, fy: float):
    ensure_foreground()
    """按客户区比例点一下（用于收掉“获得道具”弹窗）。"""
    _, ox, oy, cw, ch, _ = grab_client()
    pyautogui.moveTo(ox + cw * fx, oy + ch * fy, duration=0.1)
    pyautogui.mouseDown()
    time.sleep(0.06)
    pyautogui.mouseUp()
    time.sleep(0.15)


def click_box(box, origin_x, origin_y, client_w, client_h, name: str | None = None):
    ensure_foreground()
    dx, dy = CLICK_OFFSETS.get(name, (0, 0))
    cx = origin_x + ((box[0] + box[2]) / 2 + dx) * client_w / REF_W
    cy = origin_y + ((box[1] + box[3]) / 2 + dy) * client_h / REF_H
    pyautogui.moveTo(cx, cy, duration=0.1)
    pyautogui.mouseDown()
    time.sleep(0.06)
    pyautogui.mouseUp()
    time.sleep(0.15)


def save_frame(label: str):
    try:
        _, _, _, _, _, frame = grab_client()
        target = BASE / "steps"
        target.mkdir(exist_ok=True)
        cv2.imencode(".png", frame)[1].tofile(str(target / f"{label}.png"))
        log(f"调试截图 {target / (label + '.png')}")
    except Exception:
        pass


def wait_for(name: str, timeout: float, threshold: float | None = None,
             poll: float = 0.25):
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


def log(message: str):
    print(f"[{time.strftime('%H:%M:%S')}] {message}", flush=True)


# ----------------------------------------------------------------- flow ----

def click_template(name: str, origin, timeout: float = 5.0, threshold: float | None = None):
    box, score, geo = wait_for(name, timeout, threshold)
    if not box:
        if DEBUG:
            save_frame("timeout_" + name)
        raise RuntimeError(f"找不到「{name}」（超时 {timeout}s）")
    ox, oy, cw, ch = geo
    log(f"点击 {name}  score={score:.3f}")
    click_box(box, ox, oy, cw, ch, name)
    return box


def run_once(auto_mode: bool = False) -> bool:
    if START_DELAY > 0:
        log(f"等待 {START_DELAY:.1f} 秒后开始（请关掉脚本窗口）")
        time.sleep(START_DELAY)
    hwnd = find_window()
    if not hwnd:
        log("找不到游戏窗口")
        return False
    focused = activate(hwnd)
    log(f"窗口 {hwnd} 标题={window_title(hwnd)!r} 前台={focused}")
    if user32.GetForegroundWindow() != hwnd:
        log("无法激活游戏窗口，中止")
        return False
    if auto_mode:
        toggle_catch()
    log("开始放生流程")

    try:
        # 1. 奇波小屋
        box, score, geo = wait_for("release", 3.0)
        if not box:
            attempts = [
                ("VK p", lambda: press_game_key("p")),
                ("扫描码 p", lambda: press_scancode(0x19)),
                ("SendInput 扫描码 p", lambda: send_scancode(0x19)),
            ]
            for name, action in attempts:
                log(f"尝试打开奇波小屋：{name}")
                action()
                box, score, geo = wait_for("release", 4.0)
                if box:
                    log(f"{name} 打开成功")
                    break
            if not box:
                raise RuntimeError("没有出现「放生」按钮（奇波小屋未打开？可手动按 P 后再运行）")
        ox, oy, cw, ch = geo
        log(f"点击 放生  score={score:.3f}")
        click_box(box, ox, oy, cw, ch, "release")
        time.sleep(0.8)

        # Quick-select exists before any pets are selected; yellow confirm does not.
        click_template("quickselect", None, 6.0)
        time.sleep(0.8)

        # 3. 重置筛选（确保从干净状态开始）
        click_template("reset", None, 4.0)
        time.sleep(0.7)

        # 4. 所有小屋
        click_template("allhouse_off", None, 4.0)
        time.sleep(0.4)

        # 5. 勾选资质
        if not TALENTS or any(talent not in {"t1", "t2", "t3", "t4", "t5"} for talent in TALENTS):
            raise RuntimeError("资质配置无效")
        for talent in dict.fromkeys(TALENTS):
            click_template(talent, None, 3.0)
            time.sleep(0.3)

        # 6. 快速选择里的确认
        click_template("confirm_quick", None, 4.0)
        log("等待拉取数据…")

        # 7. 确认放生（可能要等几秒）
        box, geo = wait_for_free(20.0)
        if not box:
            raise RuntimeError("没有出现「确认放生」按钮")
        ox, oy, cw, ch = geo
        log("点击 确认放生")
        click_box(box, ox, oy, cw, ch)
        time.sleep(1.0)

        # A missing confirmation is a failure, never proof of an empty selection.
        click_template("confirm_final", None, 8.0)
        log("等待放生完成…")

        # 9. 等服务端结算（成功会弹“获得道具”），然后确保退出奇波小屋
        log("等待放生结算…")
        time.sleep(8.0)
        # “获得道具”弹窗：点下方空白关闭（日服提示“下の空白部分をタップして閉じる”）
        for _ in range(2):
            log("点击下方空白关闭获得道具弹窗")
            click_fraction(0.5, 0.82)
            time.sleep(0.8)
        press_game_key("esc")
        time.sleep(1.0)
        for attempt in range(6):
            box, _, _ = wait_for("release", 1.0)
            if not box:
                break
            if attempt % 2 == 0:
                log("点右上角关闭奇波小屋")
                click_fraction(0.966, 0.038)
            else:
                log("按 ESC 退出奇波小屋")
                press_game_key("esc")
            time.sleep(0.9)
        if wait_for("release", 1.0)[0]:
            log("仍停留在奇波小屋，退出失败（可能有获得道具弹窗没关掉）")
            return False
        log("完成，已回到大世界")
        return True

    except Exception as error:  # noqa: BLE001
        if DEBUG:
            save_frame("error")
        log(f"中止：{error}")
        return False
    finally:
        if auto_mode:
            toggle_catch()


# ------------------------------------------------------------ probe/auto ----

def probe():
    hwnd = find_window()
    if not hwnd:
        log("找不到游戏窗口")
        return
    activate(hwnd)
    _, ox, oy, cw, ch, frame = grab_client()
    log(f"客户区 {cw}x{ch}")
    for name in THRESHOLDS:
        box, score = locate(frame, name)
        status = "OK" if box else "no"
        log(f"{status:2s} {name:22s} score={score:.3f} box={box}")
    debug = BASE / "debug_screen.png"
    cv2.imencode(".png", frame)[1].tofile(str(debug))
    log(f"截图已保存 {debug}")


def auto_log(path: str, cooldown: float = 600.0):
    file = Path(path)
    if not file.exists():
        log(f"日志不存在：{file}")
        return
    position = file.stat().st_size
    log(f"监听日志 {file}")
    last_run = 0.0
    while True:
        try:
            size = file.stat().st_size
            if size < position:
                position = 0
            if size > position:
                with file.open("r", encoding="utf-8", errors="ignore") as stream:
                    stream.seek(position)
                    fresh = stream.read()
                position = size
                if "仓库可能已满" in fresh and time.time() - last_run > cooldown:
                    log("检测到仓库已满，开始放生")
                    run_once(auto_mode=True)
                    last_run = time.time()
        except Exception as error:  # noqa: BLE001
            log(f"监听出错：{error}")
            time.sleep(5)
        time.sleep(2)


def main():
    global CATCH_TOGGLE_KEY
    parser = argparse.ArgumentParser()
    parser.add_argument("--probe", action="store_true", help="只识别不点击")
    parser.add_argument("--debug", action="store_true", help="失败/超时时保存调试截图")
    parser.add_argument("--once", action="store_true", help="非交互执行一次（供 Kibo 调用）")
    parser.add_argument("--delay", type=float, default=0.0, help="启动前等待秒数")
    parser.add_argument("--pid", type=int, default=0, help="只激活该进程的游戏窗口")
    parser.add_argument("--result", metavar="PATH", help="把执行结果写入这个文件")
    parser.add_argument("--auto-log", metavar="PATH", help="监听 kibo.log，出现仓库已满自动放生")
    parser.add_argument("--catch-toggle-key", metavar="KEY",
                        help="自动模式开始/结束时按一下这个键来开关自动捕捉（例如 f8）")
    parser.add_argument("--talents", default="t1,t2",
                        help="要放生的资质，逗号分隔：t1=天赋平平 t2=略有才能 t3=充满潜力 t4=天资出众 t5=天赋异禀")
    args = parser.parse_args()
    global START_DELAY, TARGET_PID
    START_DELAY = max(0.0, min(30.0, args.delay))
    TARGET_PID = args.pid
    CATCH_TOGGLE_KEY = args.catch_toggle_key
    global TALENTS
    picked = [item.strip() for item in str(args.talents).split(",") if item.strip() in ("t1", "t2", "t3", "t4", "t5")]
    if picked:
        TALENTS = picked

    global DEBUG
    DEBUG = args.debug
    if args.probe:
        probe()
    elif args.auto_log:
        auto_log(args.auto_log)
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
