"""Offline tests for the automation report exporter. No running game needed."""
import csv
import json
from pathlib import Path
import tempfile
import unittest

from cdda_report import Recorder


class ReportTests(unittest.TestCase):
    def setUp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.base = Path(d.name)
        self.path = self.base / "automation-771.jsonl"
        self.rec = Recorder()
        self.reply = {"telemetry": str(self.path), "session": "771"}
        self.turn = 5212800

    def send(self, kind, text="", **data):
        row = dict(kind=kind, turn=self.turn, wall_ms=1798253820000 + self.turn, text=text, **data)
        with self.path.open("ab") as f:
            f.write(json.dumps(row, ensure_ascii=False).encode() + b"\n")

    def pages(self):
        return self.rec.update(self.reply)

    def test_action_timings_keep_all_rows_and_bound_display_to_last_100(self):
        self.send("start", "步行与驾驶", checks=[])
        self.send("timing", action="drive", total_ms=304, sim_ms=130.25, map_ms=150.5,
                  monster_ms=95.25, fire_ms=35, shifts=1, loads=1, scanned=10, steps=20)
        for ms in range(1, 101):
            self.turn += 1
            self.send("timing", action="walk", total_ms=ms, sim_ms=ms / 10, map_ms=0,
                      animal_ms=ms / 10, shifts=int(ms % 10 == 0), loads=0, records=100000,
                      remote=95000, pending=90000, departures=23, scanned=32, processed=12, steps=36)
        self.send("end")
        pages = self.pages()
        body = pages["性能监控"]
        self.assertIn("最近 100 次", body)
        self.assertIn("模拟  5.050 / 9.500 / 10.000", body)
        self.assertIn("总计  50.500 / 95.000 / 100.000", body)
        self.assertIn("驾驶  ·  1 次", body)
        self.assertIn("步行  ·  100 次", body)
        self.assertIn("跨地图边界  ·  11 次", body)
        self.assertIn("模拟 130.250  ·  怪物", body)
        self.assertIn("慢样本 2 / 101 次", body)
        self.assertIn("远程暂缓 90000", body)
        self.assertIn("地块月步 36", body)
        self.assertIn("性能监控", pages["测试报告"])
        self.assertEqual(len(self.rec.timing_chart()), 100)
        self.send("timing", action="other", total_ms=999, sim_ms=2)
        latest = self.pages()
        self.assertEqual(latest["测试报告"], pages["测试报告"])
        self.assertIn("上次测试  ·  步行与驾驶", latest["性能监控"])
        self.assertIn(body, latest["性能监控"])
        self.assertEqual(self.rec.timing_chart(), ((999, 2),))
        self.rec = Recorder()
        self.assertEqual(latest, self.pages())
        with (self.rec.case.folder / "性能监控.csv").open(encoding="utf-8-sig") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual(len(rows), 101)
        self.assertEqual(rows[0]["场景"], "驾驶")
        self.assertEqual(rows[0]["地图毫秒"], "150.5")
        self.assertEqual(rows[0]["最耗时模拟分项"], "怪物")
        self.assertEqual(rows[1]["慢样本"], "0")
        self.assertEqual(rows[-1]["慢样本"], "1")
        self.assertEqual(rows[-1]["处理地块数"], "12")
        self.send("start", "新场景", checks=[])
        self.assertIn("等待游戏发送", self.pages()["性能监控"])

    def test_action_timings_are_distinct_from_scheduler_and_invalid_rows(self):
        self.send("performance", active=3, due=1, processed=1, backlog=0, ms=40, peak_ms=75)
        self.send("timing", action="walk", total_ms=1, sim_ms=-1)
        self.send("timing", action="walk", total_ms=2, sim_ms=float("nan"))
        self.send("timing", action="walk", total_ms=2)
        self.send("timing", action="walk", sim_ms=17)
        self.send("timing", action="walk", total_ms=17, sim_ms=16, region_ms=16)
        pages = self.pages()
        self.assertEqual(self.rec.skipped, 4)
        self.assertIn("模拟 40.000 毫秒", pages["性能监测"])
        self.assertIn("慢样本 1 / 1 次", pages["性能监控"])
        self.assertIn("区域生态  16.000", pages["性能监控"])
        self.assertNotIn("模拟 40.000 毫秒", pages["性能监控"])
        self.assertNotIn("地图（不含模拟）", pages["性能监控"])

    def test_full_action_breakdown_separates_simulation_and_map_costs(self):
        self.send("start", "驾驶性能", checks=[])
        self.send("timing", action="drive", total_ms=9, sim_ms=8, animal_ms=6, npc_ms=2,
                  map_ms=1, shifts=0, rest_ms=0, build="MSVC /O2")
        self.send("timing", action="drive", total_ms=100, sim_ms=4, monster_ms=3, npc_ms=1,
                  map_ms=6, shifts=2, loads=1, io_ms=40, gen_ms=8, cache_ms=6, vision_ms=4,
                  spawn_ms=3, vehicle_ms=7, ai_ms=9, render_ms=11, rest_ms=2,
                  io_reads=7, io_hits=180, generations=1, build="MSVC /O2",
                  prefetch_queued=9, prefetch_probes=8, prefetch_prepared=4,
                  prefetch_hits=2, prefetch_discarded=1, prefetch_pending=1, prefetch_ms=12.5)
        pages = self.pages()
        body = pages["性能监控"]
        for label in ("驾驶跨界  ·  慢样本", "编译版本  MSVC /O2",
                      "最大分项  子地图读取与解析  40.000 毫秒  ·  40.0%",
                      "驾驶未跨界  ·  1 次", "驾驶跨界  ·  1 次", "跨地图边界  ·  1 次",
                      "就绪 4  ·  命中 2  ·  丢弃 1", "空闲耗时 12.500 毫秒",
                      "子地图读取 7 次  ·  缓存命中 180 次", "地图生成 1 次",
                      "地图加载与偏移  6.000", "未分类  2.000", "其中世界模拟", "怪物  3.000"):
            self.assertIn(label, body)
        self.assertIn("编译版本  MSVC /O2", pages["测试报告"])
        self.assertEqual(self.rec.timing_chart(), ((9, 8, 0, 0), (100, 4, 40, 2)))
        with (self.rec.case.folder / "性能监控.csv").open(encoding="utf-8-sig") as f:
            first, second = csv.DictReader(f)
        self.assertEqual(first["整次动作最大分项"], "世界模拟")
        self.assertEqual(first["最耗时模拟分项"], "动物实体")
        self.assertEqual(second["编译版本"], "MSVC /O2")
        self.assertEqual(second["整次动作最大分项"], "子地图读取与解析")
        self.assertEqual(second["最大分项毫秒"], "40")
        self.assertEqual(second["地图生成次数"], "1")
        self.assertEqual(second["预读累计命中"], "2")
        self.assertEqual(second["空闲预读累计毫秒"], "12.5")
        self.assertEqual(second["缓存命中次数"], "180")
        fields = ("模拟阻塞", "地图", "子地图读取与解析", "地图生成", "地图缓存",
                  "大地图视野", "实体加载", "车辆移动", "泡内 AI", "绘制刷新", "未分类")
        self.assertEqual(sum(int(second[name + "毫秒"]) for name in fields), 100)
        self.rec = Recorder()
        self.assertEqual(self.pages(), pages)

    def test_visual_costs_replace_parents_only_in_refined_comparison(self):
        self.send("start", "驾驶视野", checks=[])
        self.send("timing", action="drive", total_ms=111, sim_ms=2, rest_ms=5, shifts=1,
                  vision_ms=4, cache_ms=41, render_ms=59,
                  fov_ms=8, visibility_ms=12, sunlight_ms=5, lighting_ms=14, cache_other_ms=2,
                  memory_prepare_ms=3, memory_scan_ms=11, memory_deferred_ms=18,
                  tiles_ms=17, present_ms=4, render_other_ms=6, fov_calls=2, visibility_layers=5,
                  light_calls=1, memory_scans=1, memory_deferred_scans=3, tile_draws=1, present_calls=1)
        self.send("end")
        pages = self.pages()
        body = pages["性能监控"]
        self.assertLess(body.index("视野与绘制  ·  本次动作"), body.index("最近 1 次"))
        for name in ("性能监控", "测试报告"):
            for label in ("最大分项  绘制刷新  59.000", "拆分后最大分项  省帧记忆扫描  18.000",
                          "本地视野 20.000  ·  光照 19.000  ·  地图记忆 32.000",
                          "视野与绘制  ·  全程累计 1 次", "省帧扫描 18.000（3 次）",
                          "传播 2 次  ·  判定 5 层  ·  光照 1 次"):
                self.assertIn(label, pages[name])
        self.assertEqual(self.rec.timing_chart(), ((111, 2, 59, 1),))
        with (self.rec.case.folder / "性能监控.csv").open(encoding="utf-8-sig") as f:
            row, = csv.DictReader(f)
        self.assertEqual(row["整次动作最大分项"], "绘制刷新")
        self.assertEqual(row["拆分后最大分项"], "省帧记忆扫描")
        self.assertEqual(row["拆分后最大分项毫秒"], "18")
        self.assertEqual(row["大地图视野毫秒"], "4")
        self.assertEqual(row["省帧记忆扫描次数"], "3")
        for parent, parts in (("地图缓存", ("本地视野", "光照", "其他地图缓存")),
                              ("绘制刷新", ("地图记忆", "其余图块绘制", "屏幕提交", "其他绘制刷新"))):
            self.assertEqual(sum(float(row[key + "毫秒"]) for key in parts), float(row[parent + "毫秒"]))
        self.rec = Recorder()
        self.assertEqual(self.pages(), pages)

    def test_visual_stats_exclude_partial_legacy_and_invalid_samples(self):
        for invalid in ({"fov_calls": True}, {"light_calls": -1}, {"visibility_layers": 0.25},
                        {"memory_scan_ms": -0.1}, {"present_ms": float("inf")}):
            self.send("timing", action="walk", total_ms=2, sim_ms=0, **invalid)
        self.send("timing", action="walk", total_ms=50, sim_ms=0, cache_ms=50, shifts=0, rest_ms=0)
        self.send("timing", action="walk", total_ms=40, sim_ms=0, shifts=0, fov_ms=40, fov_calls=999)
        self.assertNotIn("视野与绘制", self.pages()["性能监控"])
        self.assertEqual(self.rec.skipped, 5)
        for ms in range(1, 21):
            self.send("timing", action="walk", total_ms=ms, sim_ms=0, rest_ms=0, shifts=int(ms == 20),
                      cache_ms=ms, render_ms=0, fov_ms=ms, visibility_ms=0, sunlight_ms=0,
                      lighting_ms=0, cache_other_ms=0, memory_prepare_ms=0, memory_scan_ms=0,
                      memory_deferred_ms=0, tiles_ms=0, present_ms=0, render_other_ms=0,
                      fov_calls=1, visibility_layers=0, light_calls=0, memory_scans=0,
                      memory_deferred_scans=0, tile_draws=0, present_calls=0)
        body = self.pages()["性能监控"]
        self.assertIn("视野与绘制  ·  全程累计 20 次", body)
        self.assertIn("视线传播 210.000（20 次）", body)
        self.assertIn("本地视野  10.500 / 19.000 / 20.000", body)
        self.assertIn("本地视野  10.000 / 19.000 / 19.000", body)
        self.assertIn("本地视野  20.000 / 20.000 / 20.000", body)
        with (self.rec.case.folder / "性能监控.csv").open(encoding="utf-8-sig") as f:
            old, partial, *complete = csv.DictReader(f)
        self.assertEqual(old["视线传播毫秒"], "")
        self.assertEqual(partial["视线传播毫秒"], "40")
        for row in old, partial:
            self.assertEqual(row["本地视野毫秒"], "")
            self.assertEqual(row["拆分后最大分项"], "")
        self.assertEqual(complete[-1]["光照更新次数"], "0")

    def test_vehicle_redraw_and_cache_counters_survive_replay(self):
        self.send("start", "行驶中跨界", checks=[])
        self.send("timing", action="drive", total_ms=80, sim_ms=0, vehicle_steps=6,
                  vehicle_redraws=2, vehicle_skipped=4, cache_local=6, cache_full=0,
                  cache_tiles=100, cache_rebuild_tiles=400)
        body = self.pages()["性能监控"]
        self.assertLess(body.index("车辆与缓存  ·  本次动作"), body.index("最近 1 次"))
        self.assertIn("移动 6 格次  ·  重绘请求 2 次  ·  合并省略 4 次", body)
        self.assertIn("检查 100 / 400 格次  ·  减少 75.0%", body)
        self.send("timing", action="drive", total_ms=120, sim_ms=0, shifts=1, vehicle_steps=1,
                  vehicle_redraws=1, vehicle_skipped=0, cache_local=0, cache_full=1,
                  cache_tiles=600, cache_rebuild_tiles=600)
        self.send("end")
        pages = self.pages()
        for name in ("性能监控", "测试报告"):
            self.assertIn("车辆与缓存  ·  全程累计", pages[name])
            self.assertIn("移动 7 格次  ·  重绘请求 3 次  ·  合并省略 4 次", pages[name])
            self.assertIn("缓存更新  局部 6 次  ·  完整 1 次", pages[name])
            self.assertIn("检查 700 / 1000 格次  ·  减少 30.0%", pages[name])
        self.assertIn("检查 600 / 600 格次  ·  减少 0.0%", pages["性能监控"])
        with (self.rec.case.folder / "性能监控.csv").open(encoding="utf-8-sig") as f:
            first, second = csv.DictReader(f)
        for name, value in (("车辆移动格次", "6"), ("车辆重绘请求次数", "2"),
                            ("合并省略重绘次数", "4"), ("缓存局部更新次数", "6"),
                            ("缓存完整更新次数", "0"), ("缓存检查格次", "100"),
                            ("按全量更新格次", "400"), ("缓存检查减少百分比", "75.0")):
            self.assertEqual(first[name], value)
        self.assertEqual(second["缓存检查减少百分比"], "0.0")
        self.rec = Recorder()
        self.assertEqual(self.pages(), pages)

    def test_missing_and_zero_cache_work_do_not_claim_savings(self):
        self.send("timing", action="walk", total_ms=10, sim_ms=0)
        self.assertNotIn("车辆与缓存", self.pages()["性能监控"])
        for invalid in ({"vehicle_skipped": -1}, {"cache_tiles": True}, {"cache_full": 0.5}):
            self.send("timing", action="drive", total_ms=1, sim_ms=0, **invalid)
        self.send("timing", action="drive", total_ms=80, sim_ms=0, cache_tiles=10)
        self.send("timing", action="wait", total_ms=8, sim_ms=0, vehicle_steps=0,
                  vehicle_redraws=0, vehicle_skipped=0, cache_local=0, cache_full=0,
                  cache_tiles=0, cache_rebuild_tiles=0)
        body = self.pages()["性能监控"]
        self.assertIn("检查 0 / 0 格次  ·  降幅无数据", body)
        self.assertNotIn("车辆与缓存  ·  全程累计", body)
        self.assertEqual(self.rec.skipped, 3)
        with (self.rec.case.folder / "性能监控.csv").open(encoding="utf-8-sig") as f:
            old, partial, empty = csv.DictReader(f)
        self.assertEqual(old["车辆移动格次"], "")
        self.assertEqual(partial["缓存检查格次"], "10")
        self.assertEqual(empty["车辆移动格次"], "0")
        for row in old, partial, empty:
            self.assertEqual(row["缓存检查减少百分比"], "")

    def test_legacy_rows_and_invalid_new_fields_do_not_distort_action_costs(self):
        for invalid in ({"io_reads": -1}, {"ai_ms": float("nan")}, {"gen_ms": -1}):
            self.send("timing", action="walk", total_ms=100, sim_ms=0, **invalid)
        self.send("timing", action="walk", total_ms=40, sim_ms=1, map_ms=2)
        self.assertNotIn("最大分项", self.pages()["性能监控"])
        self.assertEqual(self.rec.skipped, 3)
        self.send("timing", action="walk", total_ms=0, sim_ms=0, rest_ms=0, build="MSVC /Od")
        self.assertIn("最大分项  —", self.pages()["性能监控"])
        self.assertEqual(self.rec.timing_chart(), ((40, 1), (0, 0, 0, 0)))
        with (self.rec.case.folder / "性能监控.csv").open(encoding="utf-8-sig") as f:
            legacy, current = csv.DictReader(f)
        self.assertEqual(legacy["整次动作最大分项"], "")
        self.assertEqual(legacy["未分类毫秒"], "")
        self.assertEqual(current["编译版本"], "MSVC /Od")

    def test_horde_checkpoint_uses_observed_totals_and_preserves_samples(self):
        self.send("start", "尸群统计", checks=["horde_total=14", "horde_balance=0",
                                          "horde_budget_balance=0", "horde_duplicates=0"])
        data = dict(origin=[0, 0, 0], available=True, locked=True, active=1, stored=10,
                    members=3, total=14, budget=6, duplicates=0, balance=0, budget_balance=0,
                    recovered=4, recovery_pending=3, recovery_rate=1, recovery_limit=30,
                    density=[14] + [0] * 15, indoors=1, crossed=7, changed_cells=1,
                    individuals=[dict(uid="abc", name="丧尸", pos=[1, 2, 0], age=31, state="stored")],
                    list=[dict(pos=[2, 1, 0], target=[5, 1], members=3, budget=6)])
        self.send("horde", "核对尸群样区", horde=data)
        self.send("end")
        self.assertIn("通过 4 项", self.pages()["测试报告"])
        self.assertIn("泡内 1  ·  泡外独立 10  ·  尸群成员 3", self.pages()["后台模拟"])
        for filename, values in (("尸群统计", {"丧尸实体合计": "14", "生成预算": "6", "累计模拟迁入": "4",
                                  "待放置丧尸": "3", "累计跨地块": "7", "恢复阈值": "30", "已知清除率百分比": ""}),
                                 ("丧尸个体", {"身份": "abc", "离场秒数": "31"}),
                                 ("尸群明细", {"尸群实体": "3", "目标子地图": "[5, 1]"})):
            with (self.rec.case.folder / (filename + ".csv")).open(encoding="utf-8-sig") as f:
                rows = list(csv.DictReader(f))
            self.assertEqual(len(rows), 1)
            self.assertEqual({k: rows[0][k] for k in values}, values)

    def test_horde_unavailable_and_unlocked_cannot_pass_using_stale_values(self):
        self.send("start", "未加载", checks=["horde_total=0", "horde_balance=0"])
        self.send("horde", horde=dict(available=True, locked=True, origin=[0, 0, 0], active=0,
                                     stored=0, members=0, total=0, budget=0, duplicates=0,
                                     balance=0, budget_balance=0))
        self.send("horde", horde=dict(available=False, locked=True, origin=[0, 0, 0]))
        self.send("end")
        self.assertIn("未判定 2 项", self.pages()["测试报告"])
        self.send("start", "未锁定", checks=["horde_total=0", "horde_balance=0"])
        self.send("horde", horde=dict(available=True, locked=False, origin=[0, 0, 0], active=0,
                                     stored=0, members=0, total=0, budget=0, duplicates=0))
        self.send("end")
        self.assertIn("通过 1 项  ·  失败 0 项  ·  未判定 1 项", self.pages()["测试报告"])

    def test_census_exports_only_observed_populations(self):
        self.send("start", "离场", checks=[])
        data = dict(center=[4, 7, 0], stock=34, species=[dict(name="野兔", alive=0, dead=3)])
        self.send("census", "固定样区", ecology=dict(data, local=True))
        self.send("census", "离场", ecology=dict(data, local=False))
        self.send("end")
        self.pages()
        with (self.rec.case.folder / "生态统计.csv").open(encoding="utf-8-sig") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual(len(rows), 1)
        self.assertEqual([rows[0][k] for k in ("物种", "实点", "死亡", "全区草料")],
                         ["野兔", "0", "3", "34"])
        self.assertEqual(rows[0]["自然死亡"], "")
        self.assertEqual(rows[0]["本地小猎物餐次"], "")
        self.assertEqual(rows[0]["幼体死亡"], "")
        self.assertEqual(rows[0]["幼狼小猎物餐次"], "")
        self.assertEqual(rows[0]["转入区域"], "")
        self.assertNotIn("区域生态", self.pages()["测试报告"])
        self.assertNotIn("幼体期初", self.pages()["测试报告"])
        self.assertNotIn("捕食者累计", self.pages()["测试报告"])
        self.assertNotIn("现存后代", self.pages()["测试报告"])

    def test_regional_snapshot_is_exported_once_per_census_even_when_away(self):
        self.send("start", "区域变化", checks=[])
        wolf = dict(name="狼", abstracted=7, realized=4, juvenile_abstracted=2,
                    juvenile_realized=1, added=2)
        deer = dict(name="鹿", abstracted=5, realized=3, juvenile_abstracted=1,
                    juvenile_realized=0, added=0)
        data = dict(center=[4, 7, 0], prey=345, sampled=self.turn, species=[wolf, deer])
        region = dict(cells=4, active=0, through=self.turn, months=36, vegetation=51,
                      prey=80, deer=67, wolves=28, rabbits=64, squirrels=52, pressure=45, threat=12)
        self.send("census", "实点", ecology=dict(data, local=True, region=region))
        self.turn += 86400 * 62
        self.send("census", "离场", ecology=dict(data, local=False, species=[wolf],
                  region=dict(region, active=4, through=self.turn, months=44, wolves=21)))
        self.send("end")
        report = self.pages()["测试报告"]
        self.assertIn("样区最近实点  转入区域 12 只（幼体 3）   恢复实体 7 只（幼体 1）", report)
        self.assertIn("狼群 21", report)
        with (self.rec.case.folder / "生态统计.csv").open(encoding="utf-8-sig") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual(len(rows), 2)
        self.assertEqual([rows[0][k] for k in ("转入区域", "恢复实体", "幼体转入区域", "幼体恢复实体",
                         "全区小型猎物储备", "随机补充")], ["7", "4", "2", "1", "345", "2"])
        with (self.rec.case.folder / "区域生态.csv").open(encoding="utf-8-sig") as f:
            regions = list(csv.DictReader(f))
        self.assertEqual([r["泡泡内"] for r in regions], ["1", "0"])
        self.assertEqual([regions[1][k] for k in ("记录地块", "抽象地块", "最近实点游戏秒",
                         "最近结算游戏秒", "累计地块月步数", "植被指数", "小猎物指数", "鹿群丰度",
                         "狼群丰度", "兔群丰度", "松鼠丰度", "食物压力", "危险指数")],
                         ["4", "4", str(data["sampled"]), str(self.turn), "44", "51", "80",
                          "67", "21", "64", "52", "45", "12"])

    def test_predator_sources_are_cumulative_and_separate_from_prey_counts(self):
        self.send("start", "食物供给", checks=[])
        wolf = dict(name="狼", hunted=0, predator_local=100, predator_range=32,
                    predator_kill=1, predator_carrion=4)
        rabbit = dict(name="野兔", hunted=1, predator_local=0, predator_range=0,
                      predator_kill=0, predator_carrion=0)
        for age in (1, 2):
            self.send("census", "实点", ecology=dict(local=True, start=self.turn, year_days=364,
                      sampled=self.turn + age * 364 * 86400,
                      species=[dict(wolf, predator_local=age*100), rabbit]))
        self.send("census", "离场", ecology=dict(local=False, species=[wolf]))
        self.send("end")
        self.assertIn("样区最近实点  捕食者累计 237 餐", self.pages()["测试报告"])
        with (self.rec.case.folder / "生态统计.csv").open(encoding="utf-8-sig") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual(len(rows), 4)
        self.assertEqual([r["本地小猎物餐次"] for r in rows], ["100", "0", "200", "0"])
        self.assertEqual([rows[2][k] for k in ("样区起始游戏秒", "每年天数", "邻地小猎物餐次",
                         "实体捕猎餐次", "腐肉餐次", "被捕食记录")], [str(self.turn), "364", "32", "1", "4", "0"])
        self.assertEqual(rows[3]["被捕食记录"], "1")

    def test_juvenile_counts_include_only_latest_local_sample_in_summary(self):
        self.send("start", "幼狼", checks=[])
        wolf = dict(id="mon_wolf", name="狼", juvenile_initial=1, juvenile_born=5,
                    juvenile_matured=2, juvenile_dead=3, juvenile_starved=2,
                    juvenile_in=2, juvenile_out=1, pup_meals=114)
        self.send("census", "实点", ecology=dict(local=True, species=[dict(wolf, pup_meals=88)]))
        self.send("census", "实点", ecology=dict(local=True, species=[wolf]))
        self.send("census", "离场", ecology=dict(local=False, species=[dict(wolf, pup_meals=115)]))
        self.send("end")
        report = self.pages()["测试报告"]
        self.assertIn("样区最近实点  幼体期初 1   出生 5   长成 2   死亡 3（其中饿死 2）", report)
        self.assertIn("幼狼小猎物 114 餐", report)
        with (self.rec.case.folder / "生态统计.csv").open(encoding="utf-8-sig") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual([r["幼狼小猎物餐次"] for r in rows], ["88", "114"])
        self.assertEqual([rows[1][k] for k in ("期初幼体", "幼体出生", "幼体长成", "幼体死亡",
                         "幼体饿死", "幼体迁入", "幼体迁出")], ["1", "5", "2", "3", "2", "2", "1"])

    def test_lineage_tracks_current_descendants_and_separate_death_causes(self):
        self.send("start", "代际", checks=["animal_old_age=1", "animal_starved=0"])
        deer = dict(name="鹿", alive=3, young=1, dead=1, old_age=1, descendants=2, max_generation=3)
        wolf = dict(name="狼", alive=1, young=0, dead=0, old_age=0, descendants=1, max_generation=1)
        self.send("linked", "鹿自然死亡", effect="animal_old_age", occurred=self.turn)
        self.send("census", "实点", ecology=dict(local=True, species=[deer, wolf]))
        self.send("census", "离场", ecology=dict(local=False, species=[]))
        self.send("end")
        report = self.pages()["测试报告"]
        self.assertIn("通过 2 项", report)
        self.assertIn("样区最近实点  自然死亡 1 只   现存后代 3 只   最高世代 3", report)
        with (self.rec.case.folder / "生态统计.csv").open(encoding="utf-8-sig") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual(len(rows), 2)
        self.assertEqual([rows[0][k] for k in ("物种", "死亡", "自然死亡", "现存后代", "最高世代", "幼体")],
                         ["鹿", "1", "1", "2", "3", "1"])

    def test_verified_teleports(self):
        self.send("start", "落点", checks=["teleports=2", "redirects=1", "teleport_blocked=1", "blocked=0"])
        self.send("note", "原定位置", status="arrived")
        self.send("note", "附近落点", status="redirected")
        self.send("note", "退回原地", status="blocked")
        self.send("end")
        self.assertIn("通过 4 项", self.pages()["测试报告"])

    def test_unexpected_teleport_failure_cannot_pass(self):
        self.send("start", "核验失败", checks=["errors=0"])
        self.send("note", "无法落地", status="blocked")
        self.send("end")
        self.assertIn("失败 1 项", self.pages()["测试报告"])

    def test_migration_receipt(self):
        self.send("start", "迁居", checks=["arrivals=1", "collected=1", "migration_blocked=0"])
        self.send("linked", "迁入", effect="arrivals", actor="n6", occurred=self.turn)
        self.send("linked", "苹果", effect="collected", actor="n6", occurred=self.turn,
                  item="apple", transfer="(4,3,0)/1")
        self.send("end")
        pages = self.pages()
        self.assertIn("通过 3 项", pages["测试报告"])
        self.assertIn("实际带走食品 1 件", pages["后台模拟"])
        with (self.rec.case.folder / "关联事件.csv").open(encoding="utf-8-sig") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual(rows[1]["交接编号"], "(4,3,0)/1")

    def test_animal_meals(self):
        self.send("start", "动物", checks=["hunted=1", "grazed=1", "animal_food=2", "animal_starved=1"])
        for effect in ("hunted", "grazed", "animal_food", "animal_food", "animal_starved"):
            self.send("linked", "动物", effect=effect, occurred=self.turn)
        self.send("end")
        self.assertIn("通过 4 项", self.pages()["测试报告"])
        self.assertIn("取食 2 份", self.pages()["后台模拟"])
        self.assertIn("捕食成功 1 次", self.pages()["后台模拟"])

    def test_population_is_separate_from_real_hunting(self):
        self.send("start", "种群", checks=["animal_birth=1", "animal_migration=2", "animal_mature=1", "hunted=0"])
        for effect in ("animal_birth", "animal_migration", "animal_migration", "animal_mature", "small_prey"):
            self.send("linked", "动物", effect=effect, occurred=self.turn)
        self.send("end")
        self.assertIn("通过 4 项", self.pages()["测试报告"])
        self.assertIn("缺粮迁徙 2 次  ·  出生 1 只  ·  长成 1 只", self.pages()["后台模拟"])

    def test_repopulation_sources(self):
        self.send("start", "恢复", checks=["animal_spread=1", "animal_arrival=1", "animal_restock=2"])
        for effect in ("animal_spread", "animal_arrival", "animal_restock", "animal_restock"):
            self.send("linked", "恢复", effect=effect, occurred=self.turn)
        self.send("end")
        self.assertIn("通过 3 项", self.pages()["测试报告"])
        self.assertIn("自然扩散 1 只  ·  区域迁入 1 只  ·  随机补充 2 只", self.pages()["后台模拟"])

    def test_settlement_costs(self):
        self.send("start", "据点", checks=["founded=1", "water_made=4", "boarded=1", "raid=1",
                                         "population=1", "abandoned=1", "camp_kcal=690"])
        for effect in ("founded", "boarded", "raid", "population", "abandoned"):
            self.send("linked", "据点", effect=effect, occurred=self.turn)
        for _ in range(2):
            self.send("linked", "净水", effect="purified", used=2, occurred=self.turn)
        self.send("linked", "领粮", effect="camp_meal", kcal=690, occurred=self.turn)
        self.send("end")
        self.assertIn("通过 7 项", self.pages()["测试报告"])
        self.assertIn("净水产出 4 份", self.pages()["后台模拟"])
        self.assertIn("营地领粮 690 千卡", self.pages()["后台模拟"])

    def test_finite_water_and_resupply(self):
        self.send("start", "找水", checks=["supply_search=1", "water_used=3", "drink_source=2"])
        self.send("linked", "寻找补给", effect="supply_search", actor="n7", occurred=self.turn)
        for used, left in [(2, 1), (1, 0)]:
            self.send("linked", "饮水", effect="drink_source", actor="n7", occurred=self.turn,
                      used=used, left=left, transfer="(3,5,0)/0")
        self.send("end")
        self.assertIn("通过 3 项", self.pages()["测试报告"])
        self.assertIn("饮水机用水 3 份", self.pages()["后台模拟"])
        with (self.rec.case.folder / "关联事件.csv").open(encoding="utf-8-sig") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual(rows[-1]["剩余净水份数"], "0")

    def test_linked_events_keep_actual_time(self):
        self.send("start", "关联事件", checks=["listeners=1", "contacts=1", "doors=1", "sheltered=1", "hordes=0"])
        for effect in ("listeners", "contacts", "doors", "sheltered"):
            self.send("linked", "现场变化", effect=effect, actor="n3", occurred=self.turn - 40)
        self.send("end")
        pages = self.pages()
        self.assertIn("通过 5 项", pages["测试报告"])
        self.assertIn("循声出发 1 次", pages["后台模拟"])
        self.assertIn("入室 1 次", pages["后台模拟"])
        with (self.rec.case.folder / "关联事件.csv").open(encoding="utf-8-sig") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual(len(rows), 4)
        self.assertEqual(rows[0]["发生游戏秒"], str(self.turn - 40))

    def test_numeric_checks_and_multiple_phases(self):
        self.send("start", "离开再返回", goal="观察 NPC 与明火", checks=[
            "B.background>=1", "B.resume=1", "C.catch_up == 1", "B.background_seconds=30",
            "B.catch_up_seconds = 75", "B.gap=4", "B.overlap=1", "B.exited=1",
            "B.returned=1", "C.burning_peak>3", "B.hp<80", "B.dead!=1", "turns<=109",
            "errors==0", "anomalies=0", "B.hp>100", "bad_field=0", "A.exited=0"])
        self.send("target", "妮可在泡泡外", slot="B", inside=False, hp=79, dead=False)
        self.send("target", "火灾", slot="C", inside=False, burning=5)
        self.turn += 30
        self.send("simulation", "区域推进 30 秒", slots="BC", phase="background",
                  seconds=30, gap=0, overlap=0)
        self.assertIn("进行中", self.pages()["测试报告"])
        self.turn += 79
        self.send("simulation", "补算", slots="BC", phase="catch_up", seconds=75, gap=0, overlap=1)
        self.send("simulation", "重新载入", slots="BC", phase="resume", seconds=4, gap=4, overlap=0)
        self.send("target", "返回", slot="B", inside=True, hp=79, dead=False)
        self.send("target", "熄灭", slot="C", inside=True, burning=0)
        self.send("performance", "调度", active=80, due=76, processed=64, backlog=12,
                  npcs=2, monsters=8, ms=0.5, peak_ms=2, memory_mb=1000, fps=30)
        self.send("end")
        pages = self.pages()
        self.assertIn("通过 15 项  ·  失败 1 项  ·  未判定 2 项", pages["测试报告"])
        self.assertIn("积压 12 区", pages["性能监测"])
        self.assertIn("区域推进 30 秒", pages["后台模拟"])
        self.assertIn("熄灭", pages["跟踪对象"])

    def test_one_attack_emitted_for_two_markers(self):
        self.send("start", "跨区", checks=["attacks=2", "B.fought=1", "C.fought=1"])
        for slot in ("B", "C"):
            self.send("target", slot=slot, inside=False, combat=False)
        for action in ("a", "b"):
            for slot in ("B", "C"):
                self.send("combat", "命中", action_id=action, slot=slot, stage="补算近战",
                          occurred=self.turn-5, round=1)
        self.send("end")
        pages = self.pages()
        self.assertIn("通过 3 项", pages["测试报告"])
        self.assertEqual(pages["跟踪对象"].count("命中"), 2)
        self.assertIn("07:59:55", pages["跟踪对象"])

    def test_missed_shot_and_retreat(self):
        self.send("start", "射击与撤退", checks=["shots=1", "spent=1", "B.ammo=0",
                                           "B.fled=1", "retreats=1", "C.died=5212800"])
        for slot in ("B", "C"):
            self.send("combat", "未命中", slot=slot, spent=1, damage=0, action_id="s1",
                      occurred=self.turn, stage="后台射击", round=1)
        self.send("travel", "撤退", slot="B", position=[1, 2, 0], fleeing=True, occurred=self.turn)
        self.send("target", slot="B", ammo=0, fleeing=False)
        self.send("target", slot="C", died=self.turn, dead=True)
        self.send("end")
        pages = self.pages()
        self.assertIn("通过 6 项", pages["测试报告"])
        self.assertEqual(pages["跟踪对象"].count("未命中"), 1)

    def test_unmarked_region_coverage(self):
        self.send("start", "无标记区域", checks=["gap=0", "overlap=0"])
        self.send("end")
        self.assertIn("未判定 2 项", self.pages()["测试报告"])
        self.send("start", "区域重访", checks=["gap=5", "overlap=2", "resume=2", "catch_up=1",
                                          "catch_up_seconds=60", "background_seconds=0"])
        self.send("simulation", "补算", phase="catch_up", seconds=60, gap=0, overlap=2)
        self.send("simulation", "载入", phase="resume", seconds=61, gap=1, overlap=0)
        self.send("simulation", "载入", phase="resume", seconds=64, gap=4, overlap=0)
        self.send("end")
        self.assertIn("通过 6 项", self.pages()["测试报告"])

    def test_facility_history(self):
        self.send("start", "入口", checks=["perimeter_sites=1", "perimeter_wear=2"])
        self.send("history", "入口可达", status="applied", access="exit", wear=[14, 38],
                  days=7300, visits=6, eligible=0, removed=0, broken=0, opened=0, moved=0)
        self.send("end")
        report = self.pages()["测试报告"]
        self.assertIn("通过 2 项", report)
        self.assertIn("核查 1 块  ·  磨损 2 格", report)

    def test_hazards(self):
        self.send("start", "异常", checks=["hazard_events=2", "fungal_tiles=3"])
        for effect, count in (("真菌边缘", 3), ("重叠影响，保留原状", 0)):
            self.send("hazard", effect, pos=[4, 2, 0], origin=[4, 1, 0], effect=effect, count=count, minute=72000)
        self.send("end")
        report = self.pages()["测试报告"]
        self.assertIn("通过 2 项", report)
        self.assertIn("真菌边缘 3 格", report)
        self.assertIn("重叠影响", next(self.base.rglob("异常影响.csv")).read_text(encoding="utf-8-sig"))

    def test_wild_terrain(self):
        self.send("start", "荒野", checks=["wild_tracks=3", "wild_burned=2", "wild_recovered=1",
                                        "wild_cancelled=1", "history_removed=0"])
        for key, n in (("tracks", 3), ("burned", 2), ("recovered", 1), ("cancelled", 1)):
            self.send("wilderness", "林道", pos=[1, 3, 0], effect=key, count=n, minute=4300)
        self.send("end")
        pages = self.pages()
        self.assertIn("通过 5 项", pages["测试报告"])
        self.assertIn("踩踏 3 格", pages["后台模拟"])
        self.assertTrue(next(self.base.rglob("荒野变化.csv")).is_file())

    def test_site_history(self):
        self.send("start", "多年后进城", checks=["history_sites=1", "history_skipped=1", "history_days=1825",
                                          "history_removed=3", "history_visits=2", "history_broken=1"])
        self.send("history", "保留住宅", status="occupied", days=1900)
        self.send("history", "超市初访", status="applied", days=1825, visits=2, eligible=9,
                  removed=3, broken=1, opened=1, moved=0, cargo={"apple": 3})
        self.send("end")
        pages = self.pages()
        self.assertIn("通过 6 项", pages["测试报告"])
        self.assertIn("超市初访", pages["后台模拟"])
        self.assertIn("带走 3/9 堆", pages["后台模拟"])
        path = next(self.base.rglob("地点历史.csv"))
        with path.open(encoding="utf-8-sig") as stream:
            rows = list(csv.DictReader(stream))
        self.assertEqual(len(rows), 2)
        self.assertIn("apple", rows[-1]["迁出物资"])

    def test_town_counts_each_source_and_building_once(self):
        self.send("start", "相邻分区", checks=["evac_waves=1", "evac_buildings=2", "evac_removed=3"])
        for x in (0, 0, 1):
            self.send("history", "搜寻", status="applied", days=100, visits=1, eligible=2, removed=1,
                      broken=0, opened=0, moved=0, anchor=[x, 0, 0],
                      evacuations=[dict(origin=[2, 1, 0], minute=4330, removed=1, status="applied")])
        self.send("end")
        pages = self.pages()
        self.assertIn("通过 3 项", pages["测试报告"])
        self.assertIn("撤离 1 波", pages["后台模拟"])

    def test_remains_and_disengagement(self):
        self.send("start", "撤出后重访", checks=["B.escaped=1", "C.bodies=1", "retreats=0"])
        self.send("target", slot="B", inside=False, dead=False)
        self.send("target", slot="C", inside=False, dead=True)
        self.send("travel", "脱离接触", slot="B", stage="脱离", occurred=self.turn)
        self.send("remains", "遗体", slot="C", occurred=self.turn-120, items=4)
        self.send("end")
        pages = self.pages()
        self.assertIn("通过 3 项", pages["测试报告"])
        self.assertIn("07:58:00", pages["跟踪对象"])

    def test_unobserved_is_not_zero(self):
        self.send("start", "未返回", checks=["B.gap=0", "B.overlap=0", "B.hp>=0",
                                         "B.dead=0", "B.work=0", "A.background=0"])
        self.send("target", slot="B", current=True, inside=False, hp=10, dead=False)
        self.send("target", slot="B", current=False, inside=False, hp=10, dead=False)
        self.send("end")
        self.assertIn("未判定 6 项", self.pages()["测试报告"])

    def test_safety_messages(self):
        self.send("start", "安全模式", checks=["warnings=1", "safety_stops=1", "safety_cleared=1"])
        self.send("message", "发现丧尸", status="warning", number=2)
        self.send("safety", "安全暂停", status="detected")
        self.send("message", "忽略敌人", status="info", number=1)
        self.send("safety", "安全提示已解除", status="cleared")
        self.send("end")
        pages = self.pages()
        self.assertIn("通过 3 项", pages["测试报告"])
        self.assertIn("安全提示已解除", pages["异常记录"])
        live = self.rec.case.folder / "游戏消息.txt"
        self.assertIn("游戏警告  发现丧尸  ×2", live.read_text("utf-8"))
        self.send("message", "测试后消息", status="info")
        self.assertEqual(pages, self.pages())
        self.assertNotIn("测试后消息", live.read_text("utf-8"))
        self.assertIn("测试后消息", (self.rec.ambient.folder / "游戏消息.txt").read_text("utf-8"))

    def test_fixed_fire_area_and_transient_events(self):
        self.send("start", "火灾", checks=["C.exited=1", "C.returned=1", "C.spread=1",
                                        "B.hurt=1", "B.fled=1", "B.slept=1", "B.moved=1",
                                        "B.fought=1", "B.dead=1", "B.fleeing=0"])
        self.send("target", slot="C", type="fire", current=True, inside=True, burning=1)
        self.send("target", slot="C", type="fire", current=False, inside=False, burning=1)
        self.send("target", slot="C", type="fire", current=True, inside=True, burning=8)
        self.send("target", slot="B", position=[1, 2, 0], asleep=True, hp=90)
        self.send("target", slot="B", position=[2, 3, 0], asleep=False, fleeing=True, hp=50)
        self.send("combat", slot="B", damage=80)
        self.send("target", slot="B", hp=0, dead=True, fleeing=False)
        self.send("target", slot="B", current=False)
        self.send("end")
        self.assertIn("通过 9 项  ·  失败 0 项  ·  未判定 1 项", self.pages()["测试报告"])

    def test_error_context_and_image_restrictions(self):
        self.send("start", "异常检查", checks=["errors=1", "timeouts=1", "anomalies=3"])
        self.send("command", "wait", number=41, status="pending")
        self.send("result", number=41, status="waited", elapsed_ms=100, game_seconds=1)
        self.send("target", "妮可", slot="B", position=[10, 20, 0], hp=79, current=True)
        shot = self.base / "automation-771-1.png"
        shot.write_bytes(b"\x89PNG\t")
        self.send("error", "模拟报错", seq=3, shot=str(shot))
        self.send("anomaly", "未覆盖", shot=str(self.path))
        self.send("timeout", "等待超时")
        self.send("end")
        results = self.pages()
        self.assertIn("通过 3 项", results["测试报告"])
        folder = self.rec.case.folder
        errors = (folder / "错误记录.txt").read_text("utf-8")
        for fragment in ["指令 41", "实际耗时 100 毫秒", "妮可", "10, 20", "模拟报错", "未覆盖", "等待超时"]:
            self.assertIn(fragment, errors)
        copies = list((folder / "游戏截图").glob("*.png"))
        self.assertEqual(len(copies), 1)
        self.assertEqual(copies[0].read_bytes(), shot.read_bytes())

    def test_partial_line_sanitized_path_and_restart(self):
        self.send("start", "../测试:断行", checks=["A.hp=89"])
        self.send("target", "状态", label="=abc", hp=89, slot="A")
        self.send("end")
        data = self.path.read_bytes()
        self.path.write_bytes(data[:-2])
        self.assertIn("进行中", self.pages()["测试报告"])
        self.path.write_bytes(data)
        saved = self.pages()
        self.assertIn("通过 1 项", saved["测试报告"])
        folder = self.rec.case.folder
        self.assertEqual(folder.parent, self.base / "测试记录")
        self.assertEqual(self.pages(), saved)
        self.assertEqual(Recorder().update(self.reply), saved)
        with (folder / "对象变化.csv").open(encoding="utf-8-sig") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual(len(rows), 1)
        self.assertEqual(rows[0]["名称"], "'=abc")

    def test_session_and_same_name_case_isolation(self):
        self.send("note", "准备")
        self.send("start", "同名")
        self.send("note", "第一轮")
        self.send("end")
        first = self.pages()
        folder = self.rec.case.folder
        self.send("note", "闲置")
        self.assertEqual(first, self.pages())
        self.send("start", "同名")
        self.send("note", "第二轮")
        self.send("end")
        self.pages()
        self.assertNotEqual(self.rec.case.folder, folder)
        log = (folder / "指令日志.txt").read_text("utf-8")
        self.assertIn("第一轮", log)
        self.assertNotIn("第二轮", log)
        self.assertNotIn("闲置", log)
        self.send("error", "测试结束后的错误")
        self.assertIn("测试结束后的错误", self.pages()["异常记录"])
        # Preparation, two test cases, the interval between them and a late error.
        self.assertEqual(len(list((self.base / "测试记录").iterdir())), 5)


if __name__ == "__main__":
    unittest.main()
