"""Command-only lifecycle for the native CDDA test game and its log."""
import ctypes
import mmap
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import time

TOOLS = Path(__file__).resolve().parent


def _kernel():
    from ctypes import wintypes as w
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    k.CreateEventW.argtypes = [w.LPVOID, w.BOOL, w.BOOL, w.LPCWSTR]
    k.OpenEventW.argtypes = [w.DWORD, w.BOOL, w.LPCWSTR]
    k.CreateEventW.restype = k.OpenEventW.restype = w.HANDLE
    k.WaitForSingleObject.argtypes = [w.HANDLE, w.DWORD]
    k.SetEvent.argtypes = k.CloseHandle.argtypes = [w.HANDLE]
    return k


def _name(port):
    return f"Local\\CDDA.CommandLog.{port}"


def _view(port):
    return mmap.mmap(-1, 1024 * 1024, tagname=_name(port) + ".Text")


_LOG_ACTIONS = ("status", "latest", "pin", "unpin", "minimize", "restore", "move", "resize",
                "scroll", "tab")


def _control_view(port):
    return mmap.mmap(-1, 512, tagname=_name(port) + ".Control")


def _log_control(port, operation, values):
    count = {"move": 2, "resize": 2, "scroll": 1, "tab": 1}.get(operation, 0)
    if len(values) != count or any(abs(n) > 32767 for n in values):
        raise RuntimeError(f"{operation} 需要 {count} 个整数参数，范围为 -32767 到 32767。")
    if operation == "resize" and (values[0] < 380 or values[1] < 320):
        raise RuntimeError("日志窗口最小尺寸为 380 × 320。")
    if operation == "tab" and not 1 <= values[0] <= 10:
        raise RuntimeError("页签编号应为 1 到 10。")
    if not _log(port):
        raise RuntimeError("日志尚未打开。")
    # One writer per log. No executable strings or arbitrary window handles.
    k = _kernel()
    ctypes.set_last_error(0)
    lock = k.CreateEventW(None, True, False, _name(port) + ".Writer")
    if not lock:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        if ctypes.get_last_error() == 183:
            raise RuntimeError("日志正在处理其他指令。")
        with _control_view(port) as view:
            view[0] = 0
            struct.pack_into("<Bii", view, 1, _LOG_ACTIONS.index(operation), *(values + [0, 0])[:2])
            view[0] = 1
            try:
                _wait(lambda: view[0] in (2, 3), 4, "日志窗口没有回执。")
                message = view[16:].split(b"\0", 1)[0].decode("utf-8")
                if view[0] == 3:
                    raise RuntimeError(message)
                return message
            finally:
                view[0] = 0
    finally:
        k.CloseHandle(lock)


def publish_log(port, window):
    """Expose the rendered text, without reading the desktop or another window."""
    if os.name != "nt":
        return
    if not hasattr(window, "_view"):
        window._view = _view(port)
    view = window._view
    lines = [window.plan.cget("text"),
             f"{window.game_time.cget('text')}  {window.status.cget('text')}".strip()]
    if window.alert.winfo_manager():
        lines.append(window.error_label.cget("text"))
    lines.extend(window.target_summary())
    lines.append(window.page_name)
    lines.append(window.log.get("1.0", "end-1c"))
    text = "\n".join(lines)
    data = text.encode("utf-8")[-(len(view) - 8):]
    view[:8] = bytes(8)
    view[8:8 + len(data)] = data
    view[:8] = len(data).to_bytes(8, "little")


def _read_log(port):
    if not _log(port):
        raise RuntimeError("日志尚未打开。")
    with _view(port) as view:
        for _ in range(20):
            size = int.from_bytes(view[:8], "little")
            if 0 < size <= len(view) - 8:
                text = view[8:8 + size]
                if size == int.from_bytes(view[:8], "little"):
                    return text.decode("utf-8", errors="replace")
            time.sleep(.05)
    raise RuntimeError("日志还没有显示记录。")


def register_log(root, port):
    """Tk owns the handle. A CLI signal asks Tk to exit on its own thread."""
    if os.name != "nt":
        return lambda: None
    k = _kernel()
    ctypes.set_last_error(0)
    handle = k.CreateEventW(None, True, False, _name(port))
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())
    if ctypes.get_last_error() == 183:  # ERROR_ALREADY_EXISTS
        k.CloseHandle(handle)
        return None

    view = _control_view(port)
    view[0] = 0

    def check():
        if k.WaitForSingleObject(handle, 0) == 0:
            root.destroy()
        else:
            if view[0] == 1:
                try:
                    index, a, b = struct.unpack_from("<Bii", view, 1)
                    message = root.command_log.control(_LOG_ACTIONS[index], a, b)
                    status = 2
                except Exception:
                    message, status = "日志窗口无法执行此操作。", 3
                data = message.encode("utf-8")[:495]
                view[16:17 + len(data)] = data + b"\0"
                view[0] = status
            root.after(120, check)

    root.after(120, check)

    def release():
        view.close()
        k.CloseHandle(handle)
    return release


def _log(port, close=False):
    k = _kernel()
    handle = k.OpenEventW(2, False, _name(port))
    if not handle:
        if ctypes.get_last_error() != 2:
            raise ctypes.WinError(ctypes.get_last_error())
        return False
    try:
        if close and not k.SetEvent(handle):
            raise ctypes.WinError(ctypes.get_last_error())
        return True
    finally:
        k.CloseHandle(handle)


def _wait(test, seconds, message):
    limit = time.monotonic() + seconds
    while time.monotonic() < limit:
        if test():
            return
        time.sleep(.15)
    raise RuntimeError(message)


def _close_log(port):
    if _log(port, True):
        _wait(lambda: not _log(port), 8, "日志没有退出，已停止切换。")


def _open_log(port):
    if not _log(port):
        pythonw = Path(sys.executable).with_name("pythonw.exe")
        subprocess.Popen([str(pythonw), str(TOOLS / "cdda_start.pyw"), "--log-only",
                          "--port", str(port)], cwd=TOOLS.parent)
        _wait(lambda: _log(port), 12, "日志启动超时，请检查 Python 和 Tk。")


def _connected(port):
    try:
        # Windows may take about two seconds to report WSAECONNREFUSED.
        with socket.create_connection(("127.0.0.1", port), timeout=4):
            return True
    except ConnectionRefusedError:
        return False


def _running():
    output = subprocess.check_output(["tasklist.exe", "/FO", "CSV", "/NH"],
                                     creationflags=subprocess.CREATE_NO_WINDOW)
    return any(line.lower().startswith(b'"cataclysm') for line in output.splitlines())


def _exit_game(request, port, to_menu):
    state = request(port, "events")
    session = state["session"]

    def send(action, **fields):
        reply = request(port, action, timeout=45, session=session, **fields)
        if reply.get("session") != session or reply.get("paused"):
            raise RuntimeError("会话已改变或指令已暂停，已停止退出。")
        return reply

    def expect(reply, status, context):
        if reply.get("status") != status or reply.get("context") != context:
            raise RuntimeError(f"退出流程中断，当前界面 {reply.get('context')}，回执 {reply.get('status')}。")

    if state["paused"] or not (state["playing"] or state["context"] == "MAIN_MENU"):
        raise RuntimeError("当前有待处理提示或指令已暂停，保留游戏和日志。")
    if state["playing"]:
        send("note", text="保存当前游戏，确认返回主菜单。")
        reply = send("command", name="save")
        expect(reply, "needs_input", "YESNO")
        expect(send("key", context="YESNO", name="Y"), "sent", "YESNO")
        state = send("events", since=state["cursor"])
        expect(state, "ok", "MAIN_MENU")
        if not any(e["kind"] == "control" and e["text"] == "ended" for e in state["events"]):
            raise RuntimeError("没有收到本局结束回执，已停止切换。")
    if to_menu:
        return
    send("note", text="已在主菜单，准备关闭游戏和指令日志。")
    expect(send("menu", context="MAIN_MENU", name="QUIT"), "sent", "MAIN_MENU")
    expect(send("events", since=state["cursor"]), "ok", "YESNO")
    expect(send("key", context="YESNO", name="Y"), "sent", "YESNO")
    _wait(lambda: not _connected(port) and not _running(), 30, "仍有游戏进程，没有启动新实例。")


def manage(request, action, port, game=None, userdir="./automation-user/", world=None,
           operation=None, values=None):
    if not 1 <= port <= 65535:
        raise ValueError("端口无效")
    if action == "save-exit":
        _exit_game(request, port, True)
        return "已返回主菜单。"
    if os.name != "nt":
        raise RuntimeError("窗口管理指令适用于 Windows 原生版。")
    if action == "log":
        return _log_control(port, operation, values)
    if action == "read-log":
        return _read_log(port)
    if action == "open-log":
        _open_log(port)
        return "指令日志已打开。"
    if action == "close-log":
        _close_log(port)
        return "指令日志已关闭。"
    exe = Path(game).resolve() if game else TOOLS.parent / "cataclysm-tiles.exe"
    if action in ("start", "restart") and not exe.is_file():
        raise RuntimeError(f"找不到游戏程序 {exe}")
    if action in ("stop", "restart"):
        if _connected(port):
            _exit_game(request, port, False)
        elif _running():
            raise RuntimeError("游戏尚未连接，未关闭游戏或日志。")
        _close_log(port)
        if action == "stop":
            return "游戏与日志均已退出。"
    if _connected(port) or _running():
        raise RuntimeError("已有游戏进程或端口已占用，没有重复启动。")
    command = [str(exe), "--automation", "--port", str(port), "--userdir", userdir]
    if world:
        command.extend(["--world", world])
    proc = subprocess.Popen(command, cwd=exe.parent)
    _open_log(port)

    def ready():
        if proc.poll() is not None:
            raise RuntimeError("游戏启动失败，请查看 debug.log。")
        try:
            reply = request(port, "events", timeout=2)
        except OSError:
            return False
        return reply.get("status") == "ok" and (reply.get("playing") or
                reply.get("context") == "MAIN_MENU" or reply.get("debug_id"))

    _wait(ready, 240, "等待游戏就绪超时，保留当前进程，请检查日志。")
    request(port, "note", text="游戏与独立指令日志已连接。")
    return f"游戏与日志已启动，游戏进程 {proc.pid}，端口 {port}。"
