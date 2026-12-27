"""Launch a dedicated CDDA test game and its independent log, or reattach."""
import argparse
import os
from pathlib import Path
import socket
import subprocess
import tkinter.messagebox as dialogs

from cdda_log import run


def restore_log(port):
    if os.name != "nt":
        return False
    import ctypes
    user = ctypes.windll.user32
    hwnd = user.FindWindowW(None, "CDDA  ·  指令日志")
    if not hwnd or user.GetPropW(hwnd, "CDDA.TestPort") != port:
        return False
    if user.IsIconic(hwnd):
        user.ShowWindow(hwnd, 9)
    user.SetForegroundWindow(hwnd)
    return True


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=18888)
    parser.add_argument("--wsl-dir", help="Linux build directory in the Ubuntu WSL distribution")
    parser.add_argument("--game", type=Path)
    parser.add_argument("--log-only", action="store_true")
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        raise ValueError("端口应在 1 至 65535 之间")
    if not args.log_only:
        try:
            with socket.create_connection(("127.0.0.1", args.port), timeout=0.6):
                pass  # The game may still be loading. Never start a second copy.
        except OSError:
            base = Path(__file__).resolve().parents[1]
            if os.name == "nt":
                existing = subprocess.check_output(
                    ["tasklist.exe", "/FI", "IMAGENAME eq cataclysm-tiles.exe", "/FO", "CSV", "/NH"],
                    creationflags=subprocess.CREATE_NO_WINDOW)
                if b'"cataclysm-tiles.exe"' in existing.lower():
                    if restore_log(args.port):
                        return
                    raise OSError("已有图形版游戏在运行。请先存档退出，再切换版本。")
            if args.wsl_dir:
                command = ["wsl.exe", "-d", "Ubuntu", "--cd", args.wsl_dir, "--", "./cataclysm"]
            else:
                game = (args.game or base / "cataclysm-tiles.exe").resolve()
                if not game.is_file():
                    raise FileNotFoundError(f"找不到已编译的游戏程序\n{game}")
                base = game.parent
                command = [str(game)]
            command.extend(["--automation", "--port", str(args.port),
                            "--userdir", "./automation-user/"])
            subprocess.Popen(command, cwd=base,
                             creationflags=subprocess.CREATE_NEW_CONSOLE if os.name == "nt" else 0)
    if not restore_log(args.port):
        run(args.port)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as error:
        dialogs.showerror("无法启动测试", str(error))
