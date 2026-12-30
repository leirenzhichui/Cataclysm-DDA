"""Exercise the real Tk layout without connecting to a game."""
import unittest
from unittest.mock import patch

try:
    import tkinter as tk
except ImportError:
    tk = None


class RegionalEcologyTests(unittest.TestCase):
    def test_regional_transfers_and_two_snapshot_times(self):
        from cdda_ecology import summary

        wolf = dict(id="mon_wolf", name="狼", initial=5, alive=4, young=1, hungry=0,
                    reserve=90, born=0, dead=0, out=0, added=1, spread=0, arrival=0,
                    starved=0, hunted=0, abstracted=5, realized=2,
                    juvenile_initial=2, juvenile_born=0, juvenile_matured=0, juvenile_dead=0,
                    juvenile_starved=0, juvenile_in=0, juvenile_out=0, pup_meals=0,
                    juvenile_abstracted=2, juvenile_realized=1)
        wolf["in"] = 1
        data = dict(start=0, sampled=86400, year_days=364, season="春", local=True,
                    center=[40, 60, 0], grass=9100, grazed=0, stores=1, stock=80,
                    capacity=95, winter=10, prey=15, growing=0, restored=0, fires=0,
                    zombies=0, micros=355, species=[wolf], history=[])
        self.assertNotIn("区域生态", summary(data))
        data.update(region=dict(cells=0, through=-1))
        self.assertIn("暂无地块记录", summary(data))
        data.update(region=dict(cells=2, active=1, through=86400*45+3661, months=3,
                                vegetation=50, prey=80, deer=67, wolves=27, rabbits=23,
                                squirrels=52, pressure=45, threat=12))
        body = summary(data)
        self.assertIn("泡泡内实点 4 只", body)
        self.assertIn("转入区域 5 只（幼体 2）   恢复实体 2 只（幼体 1）", body)
        self.assertIn("狼群 27", body)
        self.assertIn("小猎物 80", body)
        self.assertIn("小型猎物 15 份", body)
        self.assertNotIn("警告", body)
        wolf.update(realized=3, juvenile_abstracted=1)
        body = summary(data)
        self.assertIn("狼 实点与事件推算相差 -1", body)
        self.assertIn("狼幼体实点与事件推算相差 -1", body)
        remote = summary(dict(data, local=False))
        self.assertNotIn("警告", remote)
        self.assertIn("上次实点 4 只", remote)
        self.assertIn("游戏第 2 天 00:00:00", remote)
        self.assertIn("最近结算 游戏第 46 天 01:01:01", remote)


@unittest.skipIf(tk is None, "Tk is not installed")
class SurvivalDisplayTests(unittest.TestCase):
    def test_needs_and_legacy_watch(self):
        from cdda_log import target_lines

        target = dict(type="npc", current=True, inside=False, hp=80, max_hp=90, dead=False,
                      work=-1, position=[0, 0, 0], distance=200, confirmed=0, background=1,
                      catch_up=0, last_update=-1)
        self.assertNotIn("困倦", target_lines(target, True)[1])
        target.update(needs_food=True, hunger=60, thirst=80, sleepiness=96)
        self.assertIn("饥饿 60 · 口渴 80 · 困倦 96", target_lines(target, True)[1])
        target.update(needs_food=False)
        self.assertIn("无需进食", target_lines(target, True)[1])
        target.update(type="monster", diet="草食", fullness=25, reserve=83)
        self.assertIn("草食 · 饱腹 25% · 储能 83%", target_lines(target, True)[1])
        target.update(wild_meals=13, forage_stock=121, forage_limit=336, regrowing=2, regrown=10, winter_store=45)
        info = target_lines(target, True)[1]
        self.assertIn("野采 13 次", info)
        self.assertIn("本区草料 121/336 份", info)
        self.assertIn("恢复中 2 格 · 已恢复 10 次", info)
        self.assertIn("越冬 45 份", info)
        target.update(migrations=3, births=1, small_prey=15)
        info = target_lines(target, True)[1]
        self.assertIn("缺粮迁徙 3 次 · 产仔 1 只", info)
        self.assertIn("小型猎物 15 份", info)


@unittest.skipIf(tk is None, "Tk is not installed")
class LogLayoutTests(unittest.TestCase):
    def test_tenth_tab_separates_live_members_budget_and_departure_ages(self):
        from cdda_log import LogWindow, PAGES, horde_text
        from cdda_session import _log_control

        self.assertEqual(PAGES.index("尸群统计"), 9)
        with patch("cdda_session._log", return_value=False):
            with self.assertRaisesRegex(RuntimeError, "日志尚未打开"):
                _log_control(0, "tab", [10])
        self.assertFalse(horde_text(None))
        data = dict(origin=[-96, 0, 0], width=96, turn=100, locked=True, available=False)
        missing = horde_text(data)
        self.assertIn("未加载", missing)
        self.assertNotIn("实体合计", missing)
        data.update(available=True, active=1, stored=8, members=3, total=12, groups=1, budget=7,
                    identified=4, duplicates=0, departed=5, pursuing=2, searching=2, eligible=1,
                    moves=15, incoming=0, outgoing=1, deaths=1, realized=1, budget_in=0, budget_out=0,
                    spent=2, initial_total=0, elapsed=300, baseline=13, delta=-1, baseline_budget=9,
                    balance=0, budget_balance=0,
                    list=[dict(behavior="city", pos=[-7, 1, 0], target=[-5, 2], interest=69,
                               members=3, budget=7, uids=["m31", "m32"])],
                    individuals=[dict(name="丧尸", uid="1234abcd-01", state="stored", pos=[-42, 20, 0],
                                      age=300, hp=66, target=[-35, 20, 0])])
        data.update(density=[0, 3, 1, 8] + [0] * 12, indoors=1, changed_cells=4, scattered=4,
                    clustered=3, clusters=1, crossed=3, held=2)
        text = horde_text(data)
        self.assertIn("合计 12  ·  最密 8  ·  泡内室内 1", text)
        self.assertIn("4/16 格数量变化", text)
        self.assertIn("密度图与实体数量不一致", horde_text(dict(data, total=11)))
        for s in ("实体合计 12", "生成预算 7", "实体差额 +0", "(-96, 0) 至 (-1, 95)",
                  "已知清除率 —", "(-7, 1) → (-5, 2)", "泡外 300 秒", "#1234abcd-01", "列出 1/9", "m31、m32"):
            self.assertIn(s, text)
        details = dict(data, recovery_area="field", recovery_limit=3, recovery_rate=0.5,
                       recovery_grace=0, recovery_next=129600, recovery_daily=0.04, recovered=1,
                       recovery_pending=0, recovery_status="growing")
        for label in ("阈值 3", "0.5 倍", "已迁入 1", "1 天 12:00:00 后"):
            self.assertIn(label, horde_text(details))
        self.assertIn("等待安全落点", horde_text(dict(details, recovery_status="blocked", recovery_next=0)))
        warning = horde_text(dict(data, clearance=5, duplicates=1, budget_balance=-2))
        self.assertIn("警告", warning)
        self.assertIn("已知清除率 5.0%", warning)
        self.assertIn("待查", warning)
        try:
            root = tk.Tk()
        except tk.TclError as exc:
            self.skipTest(str(exc))
        self.addCleanup(root.destroy)
        root.attributes("-alpha", 0)
        with patch.object(LogWindow, "poll"), patch.object(LogWindow, "drain"):
            window = LogWindow(root, 0)
            self.assertTrue(root.bind("<Control-Key-0>"))
            window.pages["尸群统计"] = text
            window.control("tab", 10, 0)
            root.geometry("380x520")
            root.update()
            self.assertIn("实体合计 12", window.log.get("1.0", "end"))
            self.assertTrue(window.log.tag_ranges("density3"))
            self.assertTrue(window.log.tag_ranges("density0"))
            self.assertEqual(window.log.yview()[0], 0)
            window.control("scroll", 12, 0)
            self.assertFalse(window.follow)
            window.control("latest", 0, 0)
            self.assertEqual(window.log.yview()[0], 0)

    def test_ninth_tab_has_resizable_chart_and_follows_latest_at_top(self):
        from cdda_log import LogWindow, PAGES
        from cdda_report import _Timings
        from cdda_session import _log_control

        self.assertEqual(PAGES.index("性能监控"), 8)
        self.assertEqual(PAGES.index("生态统计"), 7)
        with patch("cdda_session._log", return_value=False):
            with self.assertRaisesRegex(RuntimeError, "日志尚未打开"):
                _log_control(0, "tab", [9])
            with self.assertRaisesRegex(RuntimeError, "页签编号"):
                _log_control(0, "tab", [11])
        try:
            root = tk.Tk()
        except tk.TclError as exc:
            self.skipTest(str(exc))
        self.addCleanup(root.destroy)
        root.attributes("-alpha", 0)
        with patch.object(LogWindow, "poll"), patch.object(LogWindow, "drain"):
            window = LogWindow(root, 0)
            timings = _Timings()
            for index in range(100):
                timings.add(dict(action="walk", total_ms=index, sim_ms=index / 2), "08:30:00")
            window.pages["性能监控"] = timings.summary(detailed=True)
            window.timings = tuple((r["total_ms"], r["sim_ms"]) for r in timings.recent)
            window.control("tab", 9, 0)
            for width in (590, 380, 820, 380):
                root.geometry(f"{width}x680")
                root.update()
                self.assertLess(window.chart.winfo_width(), window.log.winfo_width())
                self.assertGreater(len(window.chart.find_all()), 100)
                self.assertEqual(window.log.yview()[0], 0)
            window.control("scroll", 15, 0)
            self.assertFalse(window.follow)
            window.control("latest", 0, 0)
            self.assertEqual(window.log.yview()[0], 0)
            timings.add(dict(action="drive", build="MSVC /O2", total_ms=155,
                             sim_ms=4, render_ms=150, rest_ms=1, shifts=2), "08:30:01")
            window.pages["性能监控"] = timings.summary(detailed=True)
            window.timings = ((155, 4, 150, 2),)
            window.render_page()
            for width in (380, 590, 820):
                root.geometry(f"{width}x680")
                root.update()
                canvas = window.chart
                self.assertLess(canvas.winfo_width(), window.log.winfo_width())
                self.assertEqual(1, sum(canvas.type(i) == "oval" for i in canvas.find_all()))
                headers = [canvas.bbox(i) for i in canvas.find_all()
                           if canvas.type(i) == "text" and canvas.itemcget(i, "text") != "16"]
                self.assertEqual(len(headers), 4)
                self.assertGreaterEqual(headers[0][0], 0)
                self.assertLess(headers[-1][2], canvas.winfo_width())
                for left, right in zip(headers, headers[1:]):
                    self.assertLess(left[2], right[0])
            window.select_page(0)
            self.assertIsNone(window.chart)

    def test_fixed_ecology_tab_and_chart(self):
        import cdda_ecology
        from cdda_log import LogWindow, PAGES

        row = dict(id="rabbit", name="野兔", initial=5, alive=4, young=0, hungry=0,
                   reserve=90, born=1, dead=2, out=1, added=0, spread=1, arrival=1,
                   starved=1, hunted=1)
        row["in"] = 1
        data = dict(start=0, sampled=86400, year_days=364, season="春", local=True,
                    center=[40, 60, 0], grass=9100, grazed=3, stores=1, stock=80,
                    capacity=95, winter=10, prey=0, growing=3, restored=1, fires=0,
                    zombies=0, micros=355, species=[row],
                    history=[[0, {"rabbit": 5}], [86400, {"rabbit": 4}]])
        body = cdda_ecology.summary(data)
        self.assertIn("野兔  5 → 4", body)
        self.assertNotIn("现存后代", body)
        self.assertNotIn("捕食者累计", body)
        self.assertNotIn("幼体期初", body)
        self.assertIn("被捕食 1 只", body)
        prey = dict(row, predator_local=0, predator_range=0, predator_kill=0, predator_carrion=0)
        wolf = dict(prey, id="wolf", name="狼", hunted=0, predator_local=1200,
                    predator_range=304, predator_kill=1, predator_carrion=6)
        diet = cdda_ecology.summary(dict(data, species=[prey, wolf]))
        self.assertIn("捕食者累计 1511 餐   本地小猎物 1200   邻地小猎物 304   实体捕猎 1   腐肉 6", diet)
        self.assertIn("被捕食 1 只", diet.split("野兔  5 → 4")[1].split("狼  5 → 4")[0])
        self.assertIn("捕食者累计 1511 餐", diet.split("狼  5 → 4")[1])
        self.assertNotIn("捕食者累计", cdda_ecology.summary(dict(data, species=[row, wolf])))
        wolf.update(id="mon_wolf", young=1, juvenile_initial=1, juvenile_born=1,
                    juvenile_matured=1, juvenile_dead=1, juvenile_starved=1,
                    juvenile_in=1, juvenile_out=0, pup_meals=57)
        pups = cdda_ecology.summary(dict(data, species=[wolf]))
        self.assertIn("幼体期初 1   出生 1   长成 1   死亡 1（其中饿死 1）", pups)
        self.assertIn("幼狼小猎物 57 餐", pups)
        self.assertIn("捕食者累计 1511 餐", pups)
        self.assertNotIn("警告", pups)
        wolf.update(juvenile_out=1)
        self.assertIn("狼幼体实点与事件推算相差 +1", cdda_ecology.summary(dict(data, species=[wolf])))
        self.assertNotIn("警告", cdda_ecology.summary(dict(data, species=[wolf], local=False)))
        self.assertNotIn("幼体期初", cdda_ecology.summary(dict(data, species=[row, wolf])))
        row.update(old_age=1, descendants=2, max_generation=2, hunted=0)
        body = cdda_ecology.summary(data)
        self.assertIn("自然死亡 1 只   现存后代 2 只   最高世代 2", body)
        self.assertNotIn("警告", body)
        row["added"] = 1
        self.assertIn("相差 -1", cdda_ecology.summary(data))
        self.assertNotIn("警告", cdda_ecology.summary(dict(data, local=False)))
        row["added"] = 0
        data.update(region=dict(cells=2, active=0, through=86400, months=12,
                                vegetation=50, prey=80, deer=67, wolves=27, rabbits=23,
                                squirrels=52, pressure=45, threat=12))
        body = cdda_ecology.summary(data)
        try:
            root = tk.Tk()
        except tk.TclError as exc:
            self.skipTest(str(exc))
        self.addCleanup(root.destroy)
        root.attributes("-alpha", 0)
        with patch.object(LogWindow, "poll"), patch.object(LogWindow, "drain"):
            window = LogWindow(root, 0)
            window.survey = data
            window.pages["生态统计"] = body
            window.select_page(PAGES.index("生态统计"))
            for width in (590, 380, 820):
                root.geometry(f"{width}x700")
                root.update()
                self.assertLess(window.chart.winfo_width(), window.log.winfo_width())
                self.assertGreater(len(window.chart.find_all()), 10)
            window.select_page(0)
            self.assertIsNone(window.chart)

    def test_tab_labels_fit_after_narrowing_and_widening(self):
        from cdda_log import LogWindow, PAGES

        try:
            root = tk.Tk()
        except tk.TclError as exc:
            self.skipTest(str(exc))
        self.addCleanup(root.destroy)
        root.attributes("-alpha", 0)
        with patch.object(LogWindow, "poll"), patch.object(LogWindow, "drain"):
            window = LogWindow(root, 0)
            for width in (590, 380, 800, 380, 590):
                with self.subTest(width=width):
                    root.geometry(f"{width}x700")
                    root.update()
                    rows = {}
                    for title, button in zip(PAGES, window.buttons):
                        self.assertEqual(button.cget("text"), title)
                        self.assertGreaterEqual(button.winfo_width(), button.winfo_reqwidth())
                        rows.setdefault(button.winfo_y(), []).append(button)
                    for buttons in rows.values():
                        self.assertEqual(buttons[0].winfo_x(), 0)
                        end = buttons[-1].winfo_x() + buttons[-1].winfo_width()
                        self.assertEqual(end, window.tabs.winfo_width())


if __name__ == "__main__":
    unittest.main()
