"""Integration checks against a dedicated test game at its main menu or player prompt.

Run with python tools/test_cdda_automation.py PORT. Does not move the character.
"""
import socket
import sys
import time
import unittest
from unittest.mock import Mock, patch

from cdda_automation import request
from cdda_log import describe, error_summary, region_text
from cdda_session import _exit_game, _log_control

PORT = None


class DebugLog(unittest.TestCase):
    def test_summaries(self):
        self.assertEqual(error_summary("submap (396,945,0) was already loaded"),
                         "子地图 (396,945,0) 重复加载")
        self.assertEqual(error_summary("file x did not contain the expected submap (396,944,-1)"),
                         "存档中缺少子地图 (396,944,-1)")
        self.assertEqual(error_summary("unknown error"), "")

    def test_debug_labels(self):
        self.assertEqual(describe("debug:continue"), "跳过这一次报错")
        self.assertEqual(describe("debug:ignore"), "本次运行忽略同一处报错")

    def test_region_page(self):
        self.assertIn("等待角色", region_text(None))
        sample = dict(name="测试小屋", terrain="cabin", base="home", source="test_mod",
                      method="inherited", profile="home", age=1825, block_sites=1, sector_sites=1,
                      city_sites=0, enabled=True, resources=25, defense=12, activity=8,
                      flammability=20, recovery=0, animals=0, guard="special", loot=True)
        self.assertIn("特殊地点保护", region_text(sample))
        self.assertIn("test_mod", region_text(sample))
        self.assertNotIn("首访规则允许", region_text(sample))
        sample.update(guard="", status="applied", days=10, visits=1, removed=1, eligible=3)
        self.assertIn("带走 1/3 堆", region_text(sample))
        self.assertIn("第 10 天结算", region_text(sample))

        sample.update(anchor=[1, 3, 0], evacuations=[dict(
            origin=[0, 0, 0], minute=4400, removed=1, limit=4, status="applied", blocked=2, late=2,
            expired=3, stops=[dict(path=[[1, 0, 0]], entrance=[1, 3, 0], anchor=[1, 3, 0],
                                   minutes=80, delay=20)])])
        sample["profile"] = "roadside_gas"
        text = region_text(sample)
        self.assertIn("沿路加油站", text)
        for label in ("城镇撤离", "本格带走 1 堆，上限 4 堆", "途中发现  东", "失效 3", "含折返 20", "沿路"):
            self.assertIn(label, text)

        sample.update(wild=dict(habitat="forest", enabled=True, source="traffic", origin=[1, 1, 0],
                                road=[2, 3, 0], minute=4365, tracks=3, burned=0, recovered=1,
                                remaining=1, cancelled=1, animals=1, marks=[[1, 3, 4365, 0]]))
        for label in ("林地", "踩踏 3 格", "待恢复 1 格", "取消 1 格", "(1,3)"):
            self.assertIn(label, region_text(sample))
        self.assertIn("居民", describe("encounter:home:(4, 3, 0)"))
        self.assertIn("劫掠者", describe("encounter:duel:(4, 3, 0)"))
        self.assertIn("丧尸", describe("encounter:monsters:(4, 3, 0)"))
        self.assertIn("守卫", describe("encounter:gunfire:(4, 3, 0)"))
        self.assertIn("避险小屋", describe("encounter:fire:(4, 3, 0)"))
        self.assertIn("扑灭火源", describe("wildfire:extinguish:(4, 3, 0)"))

        sample.update(pos=[1, 2, 0], hazard_now=72000, hazard_enabled=True, fungal_enabled=True,
                      hazards=[dict(pos=[2, 2, 0], kind="portal", since=1440, until=2880),
                               dict(pos=[0, 2, 0], kind="fungal", since=1440, until=-1)],
                      hazard_edge=dict(result="真菌边缘", minute=72000, marks=[25, 49]))
        for label in ("第 2 天封闭或到期", "真菌地表", "人流避让", "改变 2 格", "(1,2)"):
            self.assertIn(label, region_text(sample))
        self.assertIn("放置测试传送门", describe("hazard:portal:(4, 3, 0)"))

        sample.update(profile="underground_entry", access="exit", wear=[50], opened=0, last_visit=2431)
        for label in ("地下入口", "已核实下行入口", "磨损 1 格", "(2,2)", "第 2431 天"):
            self.assertIn(label, region_text(sample))

    def test_input_labels(self):
        self.assertEqual(describe("do:换弹"), "换弹")
        self.assertEqual(describe("choose:等待"), "选择 等待")
        self.assertEqual(describe("mouse:SCROLL_DOWN:20,10"), "向下滚动 (20,10)")
        self.assertIn("输入框", describe("text"))
        self.assertEqual(describe("choose"), "核对列表选项")
        self.assertEqual(describe("do:debug_lighting"), "查看光照分布")


class SessionCommands(unittest.TestCase):
    def test_horde_commands(self):
        from cdda_automation import main
        for args, expected in ((["horde"], dict(action="horde", mode="sample")),
                               (["horde", "start", "-10", "4", "0"],
                                dict(action="horde", mode="start", position=[-10, 4, 0])),
                               (["horde", "stop"], dict(action="horde", mode="stop")),
                               (["encounter", "zombies"], dict(action="encounter", mode="zombies"))):
            with patch.object(sys, "argv", ["cdda_automation", *args]), patch("builtins.print"), \
                    patch("cdda_automation.request", side_effect=[dict(session="s"), dict(status="ok")]) as send:
                self.assertEqual(main(), 0)
                send.assert_called_with(port=18888, session="s", **expected)
        for mode, pos in (("start", ["1", "2"]), ("sample", ["1", "2", "3"]), ("stop", ["1", "2", "0"])):
            with patch.object(sys, "argv", ["cdda_automation", "horde", mode, *pos]), \
                    patch("sys.stderr"), patch("cdda_automation.request") as send:
                with self.assertRaises(SystemExit):
                    main()
                send.assert_not_called()
        self.assertIn("3 只丧尸", describe("encounter:zombies:(1,2,0)"))

    def test_log_command_bounds(self):
        for operation, values in (("move", [30]), ("resize", [320, 50]), ("pin", [1]),
                                  ("scroll", [40000]), ("tab", [8])):
            with self.assertRaises(RuntimeError):
                _log_control(18888, operation, values)

    def test_pause_and_diagnostic_block_exit(self):
        for paused, context in ((True, "DEFAULTMODE"), (False, "DEBUG_MSG"), (False, "YESNO")):
            client = Mock(return_value=dict(session="s", paused=paused, context=context,
                                            playing=context == "DEFAULTMODE"))
            with self.assertRaises(RuntimeError):
                _exit_game(client, 18888, False)
            client.assert_called_once_with(18888, "events")

    def test_failed_save_does_not_quit(self):
        client = Mock(side_effect=[
            dict(session="s", paused=False, context="DEFAULTMODE", playing=True, cursor=1),
            dict(session="s", status="ok"),
            dict(session="s", status="needs_input", context="YESNO"),
            dict(session="s", status="sent", context="YESNO"),
            dict(session="s", status="ok", context="DEBUG_MSG")
        ])
        with self.assertRaises(RuntimeError):
            _exit_game(client, 18888, False)
        actions = [call.args[1] for call in client.call_args_list]
        self.assertEqual(actions, ["events", "note", "command", "key", "events"])
        self.assertEqual(client.call_args_list[2].kwargs["name"], "save")

    def test_replaced_session_cannot_confirm(self):
        client = Mock(side_effect=[
            dict(session="s", paused=False, context="DEFAULTMODE", playing=True, cursor=1),
            dict(session="s", status="ok"),
            dict(session="other", status="needs_input", context="YESNO")
        ])
        with self.assertRaises(RuntimeError):
            _exit_game(client, 18888, False)
        self.assertEqual(client.call_count, 3)


class LocalController(unittest.TestCase):
    def setUp(self):
        if PORT is None:
            self.skipTest("Requires a running dedicated CDDA test game")

    def send(self, action, **fields):
        return request(PORT, action, **fields)

    def test_region_read_only(self):
        before = self.send("events")
        if not before["playing"]:
            self.skipTest("Requires a loaded character")
        info = self.send("region")
        self.assertEqual(info["region"], before["region"])
        self.assertEqual(before["turn"], info["turn"])
        self.assertEqual([n // 24 for n in info["position"][:2]], info["region"]["pos"][:2])
        for key, width in (("sector", 32), ("block", 8)):
            self.assertEqual([v // width for v in info["region"]["pos"][:2]], info["region"][key])
        first = self.send("region-catalog", offset=0)
        second = self.send("region-catalog", offset=100)
        self.assertEqual(len(first["regions"]), 100)
        self.assertEqual(first["total"], second["total"])
        self.assertLess(first["regions"][-1]["terrain"], second["regions"][0]["terrain"])
        self.assertEqual(before["turn"], self.send("events")["turn"])

    def test_feedback(self):
        before = self.send("state")
        self.assertFalse(before["paused"], "Use an unpaused test controller")
        snapshot = self.send("events")
        self.send("plan", text="检查暂停和恢复功能。")
        self.send("note", text="暂停期间，移动指令应被拦截。")
        try:
            self.send("pause")
            rejected = self.send("move", direction="north")
            self.assertEqual(rejected["status"], "paused")
        finally:
            self.send("resume")
        after = self.send("state")
        for key in ("position", "turn", "context"):
            self.assertEqual(before.get(key), after.get(key))
        diff = self.send("events", since=snapshot["cursor"], session=snapshot["session"])
        events = diff["events"]
        self.assertEqual([item["kind"] for item in events],
                         ["plan", "note", "control", "command", "control", "command"])
        self.assertEqual(events[3]["number"], before["number"] + 1)
        self.assertEqual(describe(events[3]["text"]), "向北走一格")
        self.assertEqual(events[3]["status"], "paused")
        self.assertEqual(self.send("events", since=diff["cursor"], session=diff["session"])["events"], [])
        self.assertTrue(self.send("events", since=diff["cursor"], session="previous")["events"])

    def test_bad_input(self):
        self.assertEqual(self.send("command", session="stale", name="save")["status"],
                         "wrong_context")
        self.assertEqual(self.send("move", direction="west", steps=3)["status"], "invalid")
        self.assertEqual(self.send("command", name="invalid")["status"], "invalid")
        self.assertEqual(self.send("key", context="wrong", name="a")["status"], "wrong_context")
        with socket.create_connection(("127.0.0.1", PORT), 3) as client:
            client.sendall(b'{"action":\n')
            self.assertIn(b"invalid", client.recv(4096))
        self.assertEqual(self.send("events")["status"], "ok")

    def test_context_actions(self):
        state = self.send("state")
        info = self.send("actions")
        self.assertEqual(info["status"], "read")
        self.assertEqual(info["context"], state["context"])
        self.assertEqual(info["actions"], state["actions"])
        self.assertEqual(info["actions"], [b["name"] for b in info["bindings"]])
        self.assertTrue(all(isinstance(b["gamepad"], list) for b in info["bindings"]))
        if info["playing"]:
            self.assertTrue({"wear", "chat", "LEVEL_UP", "control_vehicle", "debug",
                             "construct", "main_menu"}.issubset(info["actions"]))
        self.assertEqual(self.send("actions", offset=-1)["status"], "invalid")
        self.assertEqual(self.send("command", name="ANY_INPUT")["status"], "invalid")
        self.assertEqual(self.send("state").get("turn"), state.get("turn"))

    def test_case_recording(self):
        before = self.send("events")
        if not before["playing"] or before.get("testing"):
            self.skipTest("Requires an idle player prompt outside an active case")
        self.assertTrue(before["telemetry"].endswith(".jsonl"))
        data = dict(name="指令记录自检", goal="验证测试边界，确保读取状态不推进时间。",
                    checks=["turns=0", "errors=0"])
        self.assertEqual(self.send("case-start", session="stale", **data)["status"], "wrong_context")
        self.assertEqual(self.send("case-start", **data)["status"], "ok")
        try:
            self.assertEqual(self.send("case-start", **data)["status"], "wrong_context")
            for pos in ([0, 0, 11], [0, 0, -11], [1000001, 0, 0]):
                self.assertEqual(self.send("teleport", session=before["session"], position=pos)["status"], "invalid")
            self.assertEqual(self.send("teleport", session="stale", position=[0, 0, 0])["status"], "wrong_context")
            self.assertEqual(self.send("state")["turn"], before["turn"])
            entries = self.send("events", session=before["session"], since=before["cursor"])
            self.assertTrue(entries["testing"])
            self.assertTrue(all("turn" in e and "wall_ms" in e for e in entries["events"]))
        finally:
            self.assertEqual(self.send("case-end")["status"], "ok")
        self.assertFalse(self.send("events")["testing"])
        self.assertEqual(self.send("case-end")["status"], "wrong_context")

    def test_list_and_text_input(self):
        before = self.send("state")
        if not before["playing"]:
            self.skipTest("Requires a player prompt")
        session = before["session"]
        self.send("plan", text="打开行动菜单，验证选项校验、文字筛选和返回。")
        reply = self.send("command", name="action_menu", session=session)
        self.assertEqual(reply["context"], "UILIST")
        try:
            info = self.send("actions")
            first = info["rows"][0]["text"]
            self.assertEqual(self.send("choose", context="UILIST", index=0, text=first + "!",
                                       session=session)["status"], "wrong_context")
            self.assertEqual(self.send("actions", offset=1)["rows"], info["rows"][1:])
            self.send("menu", context="UILIST", name="UILIST.FILTER", session=session)
            field = self.send("actions")
            self.assertEqual(field["context"], "STRING_INPUT")
            self.assertTrue(field["text_input"])
            self.assertEqual(self.send("text", context="STRING_INPUT", session=session,
                                       text=first)["status"], "sent")
            # The GUI applies input on its next render tick.
            time.sleep(.25)
            self.send("menu", context="STRING_INPUT", name="TEXT.CONFIRM", session=session)
            filtered = self.send("actions")
            self.assertEqual(filtered["context"], "UILIST")
            self.assertFalse(filtered["text_input"])
            self.assertEqual(filtered["rows"][0]["text"], first)
            self.assertLess(filtered["total"], info["total"])
            self.assertEqual(self.send("text", context="UILIST", text="x",
                                       session=session)["status"], "wrong_context")
        finally:
            if self.send("actions")["context"] == "STRING_INPUT":
                self.send("menu", context="STRING_INPUT", name="TEXT.QUIT", session=session)
            if self.send("actions")["context"] == "UILIST":
                self.send("menu", context="UILIST", name="UILIST.QUIT", session=session)
        after = self.send("state")
        for key in ("context", "turn", "position"):
            self.assertEqual(after[key], before[key])

    def test_remote_input_guards(self):
        state = self.send("state")
        category = state["context"]
        for action, fields in (("key", dict(name="ESC")), ("text", dict(text="测试")),
                               ("mouse", dict(name="MOUSE_LEFT", x=1, y=2)),
                               ("gamepad", dict(name="JOY_0"))):
            self.assertEqual(self.send(action, context="not-current", **fields)["status"],
                             "wrong_context")
        self.assertEqual(self.send("key", context=category, name="UNKNOWN_31")["status"], "invalid")
        self.assertEqual(self.send("mouse", context=category, name="MOUSE_LEFT", x=-1,
                                   y=0)["status"], "invalid")
        self.assertEqual(self.send("text", context=category, text="a")["status"], "wrong_context")
        self.assertEqual(self.send("gamepad", context=category, name="JOY_500")["status"], "invalid")
        self.send("pause")
        try:
            self.assertEqual(self.send("key", context=category, name="ESC")["status"], "paused")
            self.assertEqual(self.send("mouse", context=category, name="MOUSE_LEFT", x=1,
                                       y=1)["status"], "paused")
            self.assertEqual(self.send("actions")["status"], "read")
        finally:
            self.send("resume")
        after = self.send("state")
        self.assertEqual(after["context"], category)
        self.assertEqual(after.get("turn"), state.get("turn"))

    def test_tracking(self):
        first = self.send("events")
        if not first["playing"] or first.get("targets"):
            self.skipTest("Requires a player prompt without existing markers")
        player = self.send("state")
        try:
            tagged = self.send("watch", slot="A", type="player", label="角色")
            a = tagged["targets"][0]
            self.assertEqual(a["position"], player["position"])
            self.assertEqual(a["hp"], player["torso_hp"])
            self.assertTrue(a["inside"] and a["current"])
            duplicate = self.send("watch", slot="B", type="player", label="重复")
            self.assertEqual(duplicate["status"], "duplicate")
            area = self.send("watch", slot="B", type="fire", label="火情", position=player["position"])
            self.assertIn("burning", area["targets"][1])
            same = self.send("events", since=area["cursor"], session=area["session"])
            self.assertEqual(same["events"], [])
            self.assertEqual(same["targets"], area["targets"])
            self.assertEqual(self.send("state")["turn"], player["turn"])
        finally:
            self.send("unwatch", slot="A")
            self.send("unwatch", slot="B")
        self.assertEqual(self.send("events")["targets"], [])

    def test_fixture_requires_active_case(self):
        state = self.send("events")
        self.assertEqual(self.send("teleport", position=[0, 0, 0], session=state["session"])["status"], "wrong_context")
        for mode in ("fire", "gunfire", "duel", "monsters", "zombies", "home", "survival", "resupply", "settlement", "pasture", "feed", "hunt", "fasting", "wild", "penned", "migration", "colony", "predator", "spread", "immigrate", "reseed"):
            reply = self.send("encounter", mode=mode, session=state["session"])
            self.assertEqual(reply["status"], "wrong_context")
        for mode in ("start", "sample", "populate", "paired", "hunt", "ignite", "invade"):
            self.assertEqual(self.send("ecology", mode=mode, session=state["session"])["status"], "wrong_context")
        for mode in ("portal", "fungal", "clear"):
            self.assertEqual(self.send("hazard", mode=mode, session=state["session"])["status"], "wrong_context")

    def test_debug_outside_prompt(self):
        before = self.send("events")
        self.assertNotIn("debug_id", before)
        for mode in ("continue", "ignore"):
            reply = self.send("debug", mode=mode, session=before["session"], debug_id=1)
            self.assertEqual(reply["status"], "wrong_context")
        self.assertEqual(self.send("debug", mode="other")["status"], "invalid")
        self.assertEqual(self.send("events")["context"], before["context"])


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("Usage: python tools/test_cdda_automation.py PORT")
    PORT = int(sys.argv.pop(1))
    unittest.main()
