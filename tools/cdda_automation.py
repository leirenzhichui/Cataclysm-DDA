"""Local CDDA test controller. Run with --help for commands."""
import argparse
import json
import socket
import sys


def request(port, action, timeout=8, **fields):
    if action in ("command", "move", "wait"):
        fields["timeout_ms"] = max(1, int(timeout * 1000))
    data = json.dumps(dict(action=action, **fields), ensure_ascii=False).encode() + b"\n"
    if len(data) > 4096:
        raise ValueError("指令太长")
    with socket.create_connection(("127.0.0.1", port), timeout) as sock:
        sock.sendall(data)
        with sock.makefile("rb") as response:
            line = response.readline(2097152)
    if not line.endswith(b"\n"):
        raise ConnectionError("未收到完整回执")
    return json.loads(line)


def main():
    parser = argparse.ArgumentParser(description="CDDA 本机测试工具")
    parser.add_argument("--port", default=18888, type=int)
    sub = parser.add_subparsers(dest="action", required=True)
    session_commands = ("start", "restart", "stop", "save-exit", "close-log", "open-log", "read-log")
    for name in session_commands:
        cmd = sub.add_parser(name)
        if name in ("start", "restart"):
            cmd.add_argument("--game")
            cmd.add_argument("--userdir", default="./automation-user/")
            cmd.add_argument("--world")
    log = sub.add_parser("log", help="调整独立指令日志窗口")
    log.add_argument("operation", choices=("status", "latest", "pin", "unpin", "minimize",
                                          "restore", "move", "resize", "scroll", "tab"))
    log.add_argument("values", type=int, nargs="*")
    case = sub.add_parser("case-start", help="开始测试并指定判定条件")
    case.add_argument("name")
    case.add_argument("goal")
    case.add_argument("checks", nargs="+", help="例如 B.background>=1 B.gap=0 errors=0")
    sub.add_parser("case-end", help="结束测试并生成判定报告")
    for name in ("window", "state", "observe", "pause", "resume", "wait", "events", "screen"):
        sub.add_parser(name)
    sub.add_parser("region", help="查看当前地区识别与首访历史")
    catalog = sub.add_parser("region-catalog", help="分页查看已加载的地形规则")
    catalog.add_argument("--offset", type=int, default=0)
    actions = sub.add_parser("actions", help="当前界面支持的指令、按键和菜单项")
    actions.add_argument("--offset", type=int, default=0)
    choose = sub.add_parser("choose", help="按当前列表的行号与文字确认选项")
    choose.add_argument("context")
    choose.add_argument("index", type=int)
    choose.add_argument("text")
    mouse = sub.add_parser("mouse", help="向游戏窗口发送鼠标事件，坐标以游戏左上角为原点")
    mouse.add_argument("context")
    mouse.add_argument("name")
    mouse.add_argument("x", type=int)
    mouse.add_argument("y", type=int)
    text = sub.add_parser("text", help="向当前输入框写入一段文字")
    text.add_argument("context")
    text.add_argument("text")
    for name in ("plan", "note"):
        sub.add_parser(name).add_argument("text")
    debug = sub.add_parser("debug", help="处理当前游戏报错")
    debug.add_argument("mode", choices=("continue", "ignore"))
    debug.add_argument("debug_id", type=int, help="日志中显示的报错编号")
    for name in ("menu", "key", "command", "gamepad"):
        cmd = sub.add_parser(name)
        if name != "command":
            cmd.add_argument("context")
        cmd.add_argument("name")
    sub.add_parser("move").add_argument("direction")
    hazard = sub.add_parser("hazard", help="仅在测试用例内放置或清除临时异常源")
    hazard.add_argument("mode", choices=("portal", "fungal", "clear"))
    teleport = sub.add_parser("teleport", help="限测试中，传送至绝对大地图格并核对实际落点")
    teleport.add_argument("position", type=int, nargs=3, metavar=("X", "Y", "Z"))
    teleport.add_argument("--timeout", type=float, default=180)
    ecology = sub.add_parser("ecology", help="仅限测试案例，固定样区、布置种群或复查生态统计")
    ecology.add_argument("mode", choices=("start", "sample", "populate", "paired", "hunt", "ignite", "invade"))
    horde = sub.add_parser("horde", help="锁定或核对地表尸群样区，stop 恢复跟随玩家")
    horde.add_argument("mode", choices=("sample", "start", "stop"), nargs="?", default="sample")
    horde.add_argument("position", type=int, nargs="*", metavar="XYZ", help="绝对游戏格 X Y 0")
    encounter = sub.add_parser("encounter", help="仅限测试副本，布置交战、火场或迁居搜刮场景")
    encounter.add_argument("mode", choices=("gunfire", "fire", "duel", "monsters", "zombies", "home", "survival", "resupply", "settlement", "pasture", "feed", "hunt", "fasting", "wild", "penned", "migration", "colony", "predator", "spread", "immigrate", "reseed"))
    wildfire = sub.add_parser("wildfire", help="测试用例内选择草地、点火或扑灭单格明火")
    wildfire.add_argument("mode", choices=("inspect", "ignite", "extinguish"))
    wildfire.add_argument("position", type=int, nargs="*", metavar="XYZ")
    watch = sub.add_parser("watch", help="在地图和日志中标记对象")
    watch.add_argument("slot", choices="ABC")
    watch.add_argument("type", choices=("player", "npc", "monster", "fire"))
    watch.add_argument("label")
    watch.add_argument("position", type=int, nargs="*", metavar="XYZ")
    sub.add_parser("unwatch").add_argument("slot", choices="ABC")
    args = vars(parser.parse_args())
    if args["action"] == "watch" and len(args["position"]) != (0 if args["type"] == "player" else 3):
        parser.error("玩家无需坐标，其余对象需提供绝对坐标 X Y Z")
    if args["action"] == "window":
        from cdda_log import run
        run(args["port"])
        return 0
    try:
        if args["action"] in session_commands or args["action"] == "log":
            from cdda_session import manage
            print(manage(request, **args))
            return 0
        if args["action"] == "wildfire":
            if len(args["position"]) != (0 if args["mode"] == "inspect" else 3):
                parser.error("inspect 无需坐标，点火和扑灭需要三个绝对坐标")
        if args["action"] == "horde":
            pos = args["position"]
            if not pos:
                del args["position"]
            elif args["mode"] == "stop" or len(pos) != 3 or pos[2] != 0:
                parser.error("start 和 sample 可指定绝对游戏格 X Y 0，stop 无需坐标")
        if args["action"] in ("wildfire", "hazard", "encounter", "ecology", "horde", "teleport"):
            args["session"] = request(args["port"], "events")["session"]
        if args["action"] == "debug":
            state = request(args["port"], "events")
            if state.get("debug_id") != args["debug_id"]:
                print("当前没有这条待处理的游戏报错。", file=sys.stderr)
                return 1
            args["session"] = state["session"]
        result = request(**args)
    except RuntimeError as exc:
        print(str(exc), file=sys.stderr)
        return 1
    except (OSError, ValueError) as exc:
        print(f"连接中断，执行结果未知，请先查看日志。{exc}", file=sys.stderr)
        return 2
    print(json.dumps(result, ensure_ascii=False))
    return int(result["status"] not in {"ok", "read", "moved", "waited", "dispatched", "sent",
                                        "needs_input"})


if __name__ == "__main__":
    sys.exit(main())
