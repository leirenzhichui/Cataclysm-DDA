"""Incremental, replayable exports of the game's local automation journal."""
import csv
from collections import Counter, deque
from datetime import datetime
import hashlib
import json
from math import isfinite
import operator
from pathlib import Path
import re
import shutil

from cdda_ecology import generations, juveniles, predator_meals, regional_snapshot, transfers


PAGES = ("跟踪对象", "后台模拟", "性能监测", "异常记录", "测试报告", "性能监控")
TARGET_FIELDS = {
    "active_npc": "NPC 在活动列表", "ammo": "余弹", "died": "死亡游戏秒",
    "hp": "生命或躯干", "dead": "死亡", "work": "工作进度%", "burning": "明火格",
    "intensity": "最高火势", "furniture_lost": "家具减少", "terrain_changed": "地形变化",
    "perishable": "易腐物品", "rotten": "腐烂物品", "max_rot": "最高腐烂度%",
    "asleep": "睡眠", "fleeing": "逃跑", "combat": "锁定敌人", "inside": "泡泡内",
    "distance": "距离",
}
SIM_FIELDS = {
    "slots": "标记", "pos": "子地图", "phase": "阶段", "seconds": "区间秒（载入行不另计）",
    "steps": "步数", "gap": "遗漏秒", "overlap": "重复秒", "npcs": "NPC数", "monsters": "怪物数",
    "pending_seconds": "待处理秒", "paused_seconds": "关闭期间秒",
}
PERF_FIELDS = {
    "active": "活跃区域", "due": "到期区域", "processed": "已处理", "backlog": "积压",
    "npcs": "NPC数", "monsters": "怪物数", "ms": "模拟毫秒", "peak_ms": "峰值毫秒",
    "fps": "帧率", "memory_mb": "内存MB",
}
ACTIVITIES = {"walk": "步行", "drive": "驾驶", "wait": "等待", "teleport": "传送",
              "other": "其他", "background": "后台调度"}
SIM_TIMES = {"region_ms": "区域生态", "animal_ms": "动物实体", "npc_ms": "NPC",
             "monster_ms": "怪物", "fire_ms": "火灾", "history_ms": "地区历史",
             "restore_ms": "实体恢复", "other_sim_ms": "其他模拟"}
DETAIL_TIMES = {"io_ms": "子地图读取与解析", "gen_ms": "地图生成", "cache_ms": "地图缓存",
                "vision_ms": "大地图视野", "spawn_ms": "实体加载", "vehicle_ms": "车辆移动",
                "ai_ms": "泡内 AI", "render_ms": "绘制刷新", "rest_ms": "未分类"}
# These phases partition the action. The SIM_TIMES breakdown is nested in sim_ms.
ACTION_TIMES = {"sim_ms": "世界模拟", "map_ms": "地图加载与偏移", **DETAIL_TIMES}
# These replace cache_ms and render_ms only in the refined comparison.
VISUAL_TIMES = {
    "fov_ms": "视线传播", "visibility_ms": "可见亮度判定", "sunlight_ms": "日照",
    "lighting_ms": "其他光照", "cache_other_ms": "其他地图缓存",
    "memory_prepare_ms": "记忆区域准备", "memory_scan_ms": "常规记忆扫描",
    "memory_deferred_ms": "省帧记忆扫描", "tiles_ms": "其余图块绘制",
    "present_ms": "屏幕提交", "render_other_ms": "其他绘制刷新",
}
VISUAL_COUNTS = {
    "fov_calls": "视线传播次数", "visibility_layers": "可见亮度判定层次", "light_calls": "光照更新次数",
    "memory_scans": "常规记忆扫描次数", "memory_deferred_scans": "省帧记忆扫描次数",
    "tile_draws": "图块绘制次数", "present_calls": "屏幕提交次数",
}
VISUAL_GROUPS = {
    "local_vision_ms": ("本地视野", ("fov_ms", "visibility_ms")),
    "light_ms": ("光照", ("sunlight_ms", "lighting_ms")),
    "memory_ms": ("地图记忆", ("memory_prepare_ms", "memory_scan_ms", "memory_deferred_ms")),
}
REFINED_TIMES = {**{k: v for k, v in ACTION_TIMES.items() if k not in ("cache_ms", "render_ms")},
                 **VISUAL_TIMES}
ACTION_COUNTS = {"io_reads": "子地图读取次数", "io_hits": "缓存命中次数", "generations": "地图生成次数"}
VEHICLE_COUNTS = {
    "vehicle_steps": "车辆移动格次", "vehicle_redraws": "车辆重绘请求次数",
    "vehicle_skipped": "合并省略重绘次数", "cache_local": "缓存局部更新次数",
    "cache_full": "缓存完整更新次数", "cache_tiles": "缓存检查格次",
    "cache_rebuild_tiles": "按全量更新格次",
}
PREFETCH_COUNTS = {
    "prefetch_queued": "预读累计入队", "prefetch_probes": "预读累计探测",
    "prefetch_prepared": "预读累计就绪", "prefetch_hits": "预读累计命中",
    "prefetch_discarded": "预读累计丢弃", "prefetch_pending": "预读待处理",
}
TIMING_FIELDS = {
    "action": "场景编号", "total_ms": "总耗时毫秒", "sim_ms": "模拟阻塞毫秒", "map_ms": "地图毫秒",
    **{key: label + "毫秒" for key, label in SIM_TIMES.items()},
    "shifts": "地图偏移次数", "loads": "地图加载次数", "records": "区域记录数",
    "remote": "抽象地块数", "pending": "远程暂缓地块数", "departures": "短期记忆地块数",
    "scanned": "扫描地块数", "processed": "处理地块数", "steps": "地块月步数",
    "activity": "场景", "slow": "慢样本", "dominant": "最耗时模拟分项",
    "build": "编译版本", "bottleneck": "整次动作最大分项", "bottleneck_ms": "最大分项毫秒",
    **{key: label + "毫秒" for key, label in DETAIL_TIMES.items()}, **ACTION_COUNTS,
    **PREFETCH_COUNTS, "prefetch_ms": "空闲预读累计毫秒",
    **VEHICLE_COUNTS, "cache_reduction": "缓存检查减少百分比",
    **{key: label + "毫秒" for key, (label, _) in VISUAL_GROUPS.items()},
    **{key: label + "毫秒" for key, label in VISUAL_TIMES.items()}, **VISUAL_COUNTS,
    "refined": "拆分后最大分项", "refined_ms": "拆分后最大分项毫秒",
}
PHASE = {"background": "后台", "catch_up": "补算", "register": "登记", "resume": "载入"}
HISTORY_FIELDS = {
    "access": "外围通行", "wear": "磨损格序号",
    "evacuations": "撤离来源、路线与实取",
    "pos": "地块", "anchor": "建筑原点", "terrain": "地形", "status": "处理结果",
    "generated": "生成秒", "through": "结算秒", "days": "历史天数", "visits": "来访次数",
    "eligible": "可取堆数", "removed": "带走堆数", "broken": "破窗", "opened": "开门",
    "moved": "移位生成点", "events": "逐次来访（天、带走、破窗、开门、移位）", "cargo": "迁出物资",
}
LINKED = {"npc_conflicts": "幸存者接敌", "monster_conflicts": "怪物接敌", "departures": "开始迁居",
          "migrating": "迁居步数", "arrivals": "迁入次数", "migration_blocked": "迁居受阻",
          "supply_search": "寻找补给", "supply_empty": "未找到补给", "supply_blocked": "补给中断",
          "supply_trips": "补给迁徙", "resettling": "迁徙步数", "supply_arrivals": "抵达补给点",
          "animal_hungry": "开始觅食", "animal_fed": "投喂或采食", "grazed": "吃草",
          "animal_food": "取食份数", "scavenged": "啃食残骸", "hunted": "捕食成功",
          "animal_spread": "自然扩散", "animal_arrival": "区域迁入", "animal_restock": "随机补充",
          "animal_migration": "缺粮迁徙", "animal_birth": "产仔", "animal_mature": "长成",
          "small_prey": "小型猎物采样", "animal_starved": "动物饿死", "animal_old_age": "动物自然死亡",
          "founded": "建立据点", "population": "驻留变更", "abandoned": "据点空置",
          "purified": "净水批次", "boarded": "封窗数量", "raid": "据点遇袭", "camp_meal": "营地领粮",
          "water_carried": "带走瓶装水", "drink_source": "取水次数",
          "collected": "实际带走食品", "empty_search": "搜寻未得", "home_doors": "迁居开门",
          "listeners": "循声出发", "investigating": "循声步数", "contacts": "循声接敌",
          "stopped": "循声结束", "hordes": "尸潮转向", "escape": "开始避险", "blocked": "避险受阻",
          "evacuating": "避险步数", "sheltered": "室内避险", "doors": "避险开门"}
HISTORY_METRICS = {
    **LINKED, "water_made": "净水产量", "camp_kcal": "营地粮耗千卡", "water_used": "饮水机净水消耗份数",
    "perimeter_sites": "外围核查地块", "perimeter_wear": "外围磨损格数",
    "hazard_events": "异常影响记录", "fungal_tiles": "真菌边缘格数",
    "wild_tracks": "踩踏格数", "wild_burned": "草灌烧损格数", "wild_original": "原版烧迹格数",
    "wild_recovered": "恢复格数", "wild_cancelled": "取消恢复格数", "wild_animal": "动物避让数",
    "evac_waves": "撤离波次", "evac_buildings": "撤离搜寻建筑", "evac_removed": "撤离带走堆数",
    "history_sites": "初访结算地块", "history_skipped": "保留原状地块", "history_visits": "地块来访次数",
    "history_removed": "带走堆数", "history_broken": "破窗数", "history_opened": "开门数",
    "history_moved": "移位生成点数", "history_eligible": "可取堆数", "history_days": "最大历史天数",
}
HORDE_FIELDS = {
    "indoors": "泡内室内丧尸", "changed_cells": "数量变化地块", "scattered": "累计零散重排",
    "clustered": "累计小群成员", "clusters": "累计成群次数", "crossed": "累计跨地块", "held": "累计保留原位",
    "recovery_limit": "恢复阈值", "recovery_rate": "丧尸恢复倍率", "recovery_daily": "预计每日迁入",
    "recovery_grace": "剩余缓冲秒数", "recovery_next": "距下次恢复秒数",
    "recovery_pending": "待放置丧尸", "recovered": "累计模拟迁入", "revivals": "累计复活",
    "active": "泡内丧尸", "stored": "泡外独立丧尸", "members": "尸群实体", "total": "丧尸实体合计",
    "groups": "尸群数", "budget": "生成预算", "identified": "有身份实体", "duplicates": "重复身份",
    "departed": "离场记录", "pursuing": "追踪期", "searching": "搜索期", "eligible": "已过保护期",
    "moves": "累计离场步数", "deaths": "累计死亡", "incoming": "累计迁入", "outgoing": "累计迁出",
    "realized": "累计实体化", "spent": "累计消耗预算", "budget_in": "累计转入预算", "budget_out": "累计转出预算",
    "initial_total": "首次实体", "initial_budget": "首次预算", "clearance": "已知清除率百分比",
    "baseline": "基线实体", "baseline_budget": "基线预算", "elapsed": "已锁定秒数", "delta": "实体变化",
    "balance": "尸群实体差额", "budget_balance": "尸群预算差额",
}
FILES = {
    "尸群统计.csv": {"origin": "样区起点", "width": "边长格数", "available": "可用", "locked": "已锁定",
                 "density": "地块数量（西北起逐行）", "baseline_density": "锁定时地块数量",
                 "recovery_area": "恢复分区", "recovery_status": "恢复状态",
                 "city": "城镇", "terrain": "地形", "initial_turn": "首次统计游戏秒", **HORDE_FIELDS},
    "丧尸个体.csv": {"origin": "样区起点", "uid": "身份", "id": "类型", "name": "名称", "state": "归属",
                 "pos": "游戏格位置", "target": "目标游戏格", "hp": "生命", "age": "离场秒数",
                 "indoors": "泡内室内"},
    "尸群明细.csv": {"origin": "样区起点", "pos": "子地图位置", "target": "目标子地图", "behavior": "行为",
                 "interest": "兴趣", "members": "尸群实体", "budget": "生成预算", "uids": "成员身份样本"},
    "关联事件.csv": {"effect": "事件类型", "actor": "参与者或声源编号", "occurred": "发生游戏秒",
                 "from": "位置", "to": "目标位置", "item": "物品类型", "transfer": "交接编号",
                 "fullness": "饱腹百分比", "reserve": "储能百分比",
                 "site": "据点子地图", "population": "驻留人数", "kcal": "领粮千卡",
                 "used": "水量份数", "left": "剩余净水份数"},
    "生态统计.csv": {"center": "中心子地图", "sampled": "采样游戏秒", "season": "季节",
                 "id": "物种编号", "name": "物种", "initial": "期初", "alive": "实点", "young": "幼体",
                 "born": "出生", "dead": "死亡", "starved": "饿死", "hunted": "被捕食记录",
                 "old_age": "自然死亡", "descendants": "现存后代", "max_generation": "最高世代",
                 "in": "迁入", "out": "迁出", "added": "随机补充", "spread": "自然扩散", "arrival": "区域调入",
                 "hungry": "低饱腹", "reserve": "平均储能百分比", "stock": "全区草料", "capacity": "全区草料容量",
                 "prey": "全区小型猎物储备", "grass": "草地格数", "grazed": "啃短格数", "fires": "火场格数",
                 "zombies": "普通丧尸", "micros": "采样微秒",
                 "start": "样区起始游戏秒", "year_days": "每年天数",
                 "predator_local": "本地小猎物餐次", "predator_range": "邻地小猎物餐次",
                 "predator_kill": "实体捕猎餐次", "predator_carrion": "腐肉餐次",
                 "juvenile_initial": "期初幼体", "juvenile_born": "幼体出生",
                 "juvenile_matured": "幼体长成", "juvenile_dead": "幼体死亡",
                 "juvenile_starved": "幼体饿死", "juvenile_in": "幼体迁入",
                 "juvenile_out": "幼体迁出", "pup_meals": "幼狼小猎物餐次",
                 "abstracted": "转入区域", "realized": "恢复实体",
                 "juvenile_abstracted": "幼体转入区域", "juvenile_realized": "幼体恢复实体"},
    "区域生态.csv": {"center": "中心子地图", "local": "泡泡内", "sampled": "最近实点游戏秒",
                 "cells": "记录地块", "active": "抽象地块", "through": "最近结算游戏秒",
                 "months": "累计地块月步数", "vegetation": "植被指数", "prey": "小猎物指数",
                 "deer": "鹿群丰度", "wolves": "狼群丰度", "rabbits": "兔群丰度",
                 "squirrels": "松鼠丰度", "pressure": "食物压力", "threat": "危险指数"},
    "地点历史.csv": HISTORY_FIELDS,
    "异常影响.csv": {"pos": "大地图格", "origin": "影响来源", "effect": "处理结果",
                   "count": "真菌边缘格数", "minute": "灾变起有效分钟"},
    "荒野变化.csv": {"pos": "大地图格", "effect": "变化类别", "count": "数量", "minute": "灾变起有效分钟"},
    "对象变化.csv": {"slot": "标记", "label": "名称", "position": "坐标", "current": "当前可见数据",
                 "confirmed": "最后确认秒", "weather": "天气", "max_hp": "生命上限",
                 **TARGET_FIELDS, "event_id": "事件编号", "action_id": "动作编号",
                 "stage": "事件阶段", "occurred": "发生游戏秒", "round": "轮次", "attacker": "攻击者", "victim": "受击者", "damage": "伤害",
                 "from": "攻击位置", "to": "受击位置", "spent": "耗弹", "remaining": "射后余弹", "items": "遗体内物品数"},
    "后台模拟.csv": SIM_FIELDS, "性能记录.csv": PERF_FIELDS, "性能监控.csv": TIMING_FIELDS,
}
METRICS = {
    **{"horde_" + k: v for k, v in HORDE_FIELDS.items()},
    **HISTORY_METRICS,
    "teleports": "核对到达", "redirects": "改用邻格", "teleport_blocked": "传送退回", "mismatches": "落点不符",
    "safety_stops": "安全暂停", "safety_cleared": "自动解除", "warnings": "游戏警告",
    "attacks": "已标记的攻击数", "shots": "射击次数", "spent": "耗弹数", "retreats": "撤退步数",
    "escaped": "曾脱离接触", "bodies": "已放置遗体数", "turns": "游戏推进秒", "errors": "游戏报错", "timeouts": "超时", "anomalies": "异常总数",
    "background": "后台次数", "catch_up": "补算次数", "background_seconds": "后台秒",
    "catch_up_seconds": "补算秒", "resume": "重新载入次数", "gap": "遗漏秒", "overlap": "重复秒",
    "exited": "已离开泡泡", "returned": "离开后已返回", "burning_peak": "明火峰值格数",
    "fled": "曾逃跑", "slept": "曾睡眠", "fought": "曾进入战斗", "hurt": "曾受伤",
    "moved": "坐标曾变化", "spread": "明火曾超过起始格数",
    **TARGET_FIELDS,
}
OPS = {"=": operator.eq, "==": operator.eq, "!=": operator.ne, ">=": operator.ge,
       ">": operator.gt, "<=": operator.le, "<": operator.lt}
CHECK = re.compile(r"([ABC]\.)?([a-z_]+)\s*(==|!=|<=|>=|=|<|>)\s*(-?\d+(?:\.\d+)?)")


def _wall(row):
    return datetime.fromtimestamp(row["wall_ms"] / 1000)


def _clock(turn):
    return f"{turn // 3600 % 24:02d}:{turn // 60 % 60:02d}:{turn % 60:02d}"


def _text(value):
    if isinstance(value, bool):
        return int(value)
    if isinstance(value, str) and value.lstrip().startswith(("=", "+", "-", "@")):
        return "'" + value
    return value


def _describe(event):
    from cdda_log import describe, CONTROL, STATUS
    kind, label = event["kind"], event.get("text", "")
    status = STATUS.get(event.get("status"), "")
    number = event.get("number", 0)
    if kind == "command":
        return f"指令 {number}  {describe(label)}  {status}"
    if kind == "message":
        category = "游戏警告" if event.get("status") == "warning" else "游戏消息"
        return category + "  " + label + (f"  ×{number}" if number > 1 else "")
    if kind == "safety":
        return "安全提示  " + label
    if kind == "result":
        return (f"回执 {number}  {status}  游戏推进 {event.get('game_seconds', '—')} 秒"
                f"  实际耗时 {event.get('elapsed_ms', '—')} 毫秒")
    if kind == "control":
        return CONTROL.get(label, "状态变化")
    if kind == "error_result":
        return f"报错 #{number}  " + ("已忽略同一处" if event.get("status") == "ignored" else "已继续")
    prefix = {"start": "开始测试", "end": "结束测试", "watch": "标记", "unwatch": "取消标记",
              "plan": "计划", "note": "说明"}
    return f"{prefix.get(kind, '')}  {label}".strip()


class _Timings:
    """Bounded display windows. CSV retains every measured action in order."""
    def __init__(self):
        self.recent = deque(maxlen=100)
        self.groups = {}
        self.slow = deque(maxlen=8)
        self.peak = {}
        self.count = self.flagged = 0
        self.vehicle_totals = Counter()
        self.visual_totals = Counter()

    def add(self, row, game):
        # Unknown actions still count, but cannot create unbounded categories.
        activity = ACTIVITIES.get(row["action"], "其他")
        total, sim = row["total_ms"], row["sim_ms"]
        for key in ("total_ms", "prefetch_ms", *ACTION_TIMES, *SIM_TIMES, *VISUAL_TIMES):
            if key in row and (type(row[key]) not in (int, float) or not isfinite(row[key]) or row[key] < 0):
                raise ValueError("无效的耗时")
        for key in ("shifts", "loads", *ACTION_COUNTS, *PREFETCH_COUNTS, *VEHICLE_COUNTS, *VISUAL_COUNTS):
            if key in row and (type(row[key]) is not int or row[key] < 0):
                raise ValueError("无效的工作量")
        slow = sim >= 16 or total >= 100
        largest = max(SIM_TIMES, key=lambda key: row.get(key, 0))
        dominant = SIM_TIMES[largest] if row.get(largest, 0) else "—"
        sample = dict(row, game=game, activity=activity, slow=slow, dominant=dominant)
        sample["cache_reduction"] = self._reduction(row)
        # A legacy row may only record map and simulation. Do not infer that
        # either is the main bottleneck when the rest of the action is unknown.
        if "rest_ms" in row:
            primary = max(ACTION_TIMES, key=lambda key: row.get(key, 0))
            cost = row[primary]
            sample.update(bottleneck=ACTION_TIMES[primary] if cost else "—", bottleneck_ms=cost)
        if VISUAL_TIMES.keys() <= row.keys():
            for key, (_, parts) in VISUAL_GROUPS.items():
                sample[key] = round(sum(row[part] for part in parts), 6)
            if "rest_ms" in row:
                part = max(REFINED_TIMES, key=lambda key: row.get(key, 0))
                cost = row.get(part, 0)
                sample.update(refined=REFINED_TIMES[part] if cost else "—", refined_ms=cost)
            if VISUAL_COUNTS.keys() <= row.keys():
                self.visual_totals.update({k: sample[k] for k in (*VISUAL_TIMES, *VISUAL_GROUPS, *VISUAL_COUNTS)})
                self.visual_totals["samples"] += 1
        # A ratio of summed tile counts gives each update its proper weight.
        # Never interpret a missing counter in a legacy journal as zero.
        if all(key in row for key in VEHICLE_COUNTS):
            self.vehicle_totals.update({key: row[key] for key in VEHICLE_COUNTS})
        self.recent.append(sample)
        self.count += 1
        if slow:
            self.slow.append(sample)
            self.flagged += 1
        labels = [activity]
        if row.get("shifts"):
            labels.append("跨地图边界")
        if row["action"] in ("walk", "drive") and "shifts" in row:
            labels.append(activity + ("跨界" if row["shifts"] else "未跨界"))
        if row.get("loads"):
            labels.append("载入地图")
        for label in labels:
            if label not in self.groups:
                self.groups[label] = deque(maxlen=100)
            self.groups[label].append(sample)
        for key in ("total_ms", "sim_ms"):
            if key not in self.peak or row[key] > self.peak[key][key]:
                self.peak[key] = sample
        return sample

    @staticmethod
    def _stats(samples, key):
        values = sorted(row[key] for row in samples)
        # Nearest rank, including for runs shorter than 100 samples.
        n = len(values)
        return f"{sum(values) / n:.3f} / {values[(95 * n - 1) // 100]:.3f} / {values[-1]:.3f}"

    @staticmethod
    def _event(row):
        loading = f"  ·  地图 {row['map_ms']:.3f}" if row.get("map_ms") else ""
        primary = (f"  ·  最大分项 {row['bottleneck']} {row['bottleneck_ms']:.3f}"
                   if row.get("bottleneck_ms") else "")
        if row.get("refined_ms") and row["refined"] != row["bottleneck"]:
            primary += f"  ·  拆分后 {row['refined']} {row['refined_ms']:.3f}"
        return (f"[{row['game']}]  {row['activity']}  ·  总计 {row['total_ms']:.3f}"
                f"  ·  模拟 {row['sim_ms']:.3f}  ·  {row['dominant']}{loading}{primary}")

    @staticmethod
    def _primary(row):
        if not row.get("bottleneck_ms") or not row["total_ms"]:
            return "最大分项  —"
        share = row["bottleneck_ms"] / row["total_ms"]
        return f"最大分项  {row['bottleneck']}  {row['bottleneck_ms']:.3f} 毫秒  ·  {share:.1%}"

    @staticmethod
    def _reduction(row):
        full = row.get("cache_rebuild_tiles")
        if not full or "cache_tiles" not in row:
            return ""
        return round(100 * (full - row["cache_tiles"]) / full, 2)

    @staticmethod
    def _visual_lines(row, title):
        def cost(key):
            return f"{row[key]:.3f}"

        return [
            title + "  ·  毫秒",
            f"本地视野 {cost('local_vision_ms')}  ·  光照 {cost('light_ms')}  ·  地图记忆 {cost('memory_ms')}",
            "地图缓存内",
            f"视线传播 {cost('fov_ms')}（{row.get('fov_calls', '—')} 次）"
            f"  亮度判定 {cost('visibility_ms')}（{row.get('visibility_layers', '—')} 层）",
            f"日照 {cost('sunlight_ms')}  ·  其他光照 {cost('lighting_ms')}  ·  更新 {row.get('light_calls', '—')} 次",
            f"其余缓存 {cost('cache_other_ms')}",
            "绘制刷新内",
            f"记忆准备 {cost('memory_prepare_ms')}  ·  常规扫描 {cost('memory_scan_ms')}（{row.get('memory_scans', '—')} 次）",
            f"省帧扫描 {cost('memory_deferred_ms')}（{row.get('memory_deferred_scans', '—')} 次）",
            f"图块 {cost('tiles_ms')}（{row.get('tile_draws', '—')} 次）"
            f"  提交 {cost('present_ms')}（{row.get('present_calls', '—')} 次）",
            f"其余刷新 {cost('render_other_ms')}",
        ]

    @classmethod
    def _visual_stats(cls, samples):
        measured = [r for r in samples if "local_vision_ms" in r and VISUAL_COUNTS.keys() <= r.keys()]
        if not measured:
            return []
        counts = {key: sum(r[key] for r in measured) for key in VISUAL_COUNTS}
        return [
            f"视野明细  ·  {len(measured)} 次动作",
            *(label + "  " + cls._stats(measured, key) for key, (label, _) in VISUAL_GROUPS.items()),
            f"传播 {counts['fov_calls']} 次  ·  判定 {counts['visibility_layers']} 层  ·  光照 {counts['light_calls']} 次",
            f"记忆扫描  常规 {counts['memory_scans']} 次  ·  省帧 {counts['memory_deferred_scans']} 次",
            f"图块 {counts['tile_draws']} 次  ·  提交 {counts['present_calls']} 次",
        ]

    @classmethod
    def _vehicle_lines(cls, row, title):
        reduction = cls._reduction(row)
        saving = "降幅无数据" if reduction == "" else f"减少 {reduction:.1f}%"
        return [
            title,
            f"移动 {row.get('vehicle_steps', '—')} 格次  ·  重绘请求 {row.get('vehicle_redraws', '—')} 次"
            f"  ·  合并省略 {row.get('vehicle_skipped', '—')} 次",
            f"缓存更新  局部 {row.get('cache_local', '—')} 次  ·  完整 {row.get('cache_full', '—')} 次",
            f"检查 {row.get('cache_tiles', '—')} / {row.get('cache_rebuild_tiles', '—')} 格次  ·  {saving}",
        ]

    def summary(self, detailed=False):
        if not self.recent:
            return "等待游戏发送操作耗时样本。"
        row = self.recent[-1]
        status = "慢样本" if row["slow"] else "正常"
        scene = row["activity"] + ("跨界" if row.get("shifts") else "")
        lines = [f"性能监控  ·  {scene}  ·  {status}  ·  {row['game']}"]
        if row.get("build"):
            lines.append(f"编译版本  {row['build']}")
        lines.append(f"总计 {row['total_ms']:.3f}  ·  模拟阻塞 {row['sim_ms']:.3f}")
        if "rest_ms" in row:
            lines.append(self._primary(row))
        if "refined" in row:
            lines.append(f"拆分后最大分项  {row['refined']}  {row['refined_ms']:.3f} 毫秒")
        if detailed and "local_vision_ms" in row:
            lines += self._visual_lines(row, "视野与绘制  ·  本次动作")
        if detailed and any(key in row for key in VEHICLE_COUNTS):
            lines += self._vehicle_lines(row, "车辆与缓存  ·  本次动作")
        lines += [f"最近 {len(self.recent)} 次  ·  平均 / P95 / 峰值（毫秒）",
                  "模拟  " + self._stats(self.recent, "sim_ms"),
                  "总计  " + self._stats(self.recent, "total_ms")]
        if detailed:
            lines.append("本次耗时分布  ·  毫秒")
            for key, label in sorted(ACTION_TIMES.items(), key=lambda item: -row.get(item[0], 0)):
                if key in row:
                    lines.append(f"{label}  {row[key]:.3f}")
            if any(key in row for key in SIM_TIMES):
                lines.append("其中世界模拟  ·  毫秒")
            for key, label in SIM_TIMES.items():
                if key in row:
                    lines.append(f"{label}  {row[key]:.3f}")
            lines += ["本次工作量",
                      f"地图偏移 {row.get('shifts', '—')} 次  ·  加载 {row.get('loads', '—')} 次"]
            if any(key in row for key in ACTION_COUNTS):
                lines += [f"子地图读取 {row.get('io_reads', '—')} 次  ·  缓存命中 {row.get('io_hits', '—')} 次",
                          f"地图生成 {row.get('generations', '—')} 次"]
            lines += [f"扫描 {row.get('scanned', '—')} 块  ·  处理 {row.get('processed', '—')} 块",
                      f"地块月步 {row.get('steps', '—')}  ·  区域记录 {row.get('records', '—')}",
                      f"抽象地块 {row.get('remote', '—')}  ·  远程暂缓 {row.get('pending', '—')}",
                      f"短期记忆待移交 {row.get('departures', '—')} 块"]
            if "prefetch_ms" in row:
                lines += ["空闲预读  ·  本次地图会话累计，另计耗时",
                          f"入队 {row.get('prefetch_queued', '—')}  ·  探测 {row.get('prefetch_probes', '—')}  ·  待处理 {row.get('prefetch_pending', '—')}",
                          f"就绪 {row.get('prefetch_prepared', '—')}  ·  命中 {row.get('prefetch_hits', '—')}  ·  丢弃 {row.get('prefetch_discarded', '—')}",
                          f"空闲耗时 {row['prefetch_ms']:.3f} 毫秒"]
        if self.visual_totals:
            lines += self._visual_lines(self.visual_totals, f"视野与绘制  ·  全程累计 {self.visual_totals['samples']} 次")
        if any(self.vehicle_totals.values()):
            lines += self._vehicle_lines(self.vehicle_totals, "车辆与缓存  ·  全程累计")
        lines.append("场景统计  ·  每组最近 100 次，平均 / P95 / 峰值")
        for label, samples in self.groups.items():
            lines += [f"{label}  ·  {len(samples)} 次",
                      "模拟  " + self._stats(samples, "sim_ms"),
                      "总计  " + self._stats(samples, "total_ms")]
            lines += self._visual_stats(samples)
        lines += ["全程峰值  ·  毫秒", "模拟最高  " + self._event(self.peak["sim_ms"]),
                  "总计最高  " + self._event(self.peak["total_ms"]),
                  f"慢样本 {self.flagged} / {self.count} 次",
                  "模拟 ≥ 16 毫秒或总计 ≥ 100 毫秒"]
        if detailed and self.slow:
            lines += ["最近慢样本  ·  最新在前", *(self._event(r) for r in reversed(self.slow))]
        return "\n".join(lines)


class _Case:
    def __init__(self, source, first, offset):
        explicit = first["kind"] == "start"
        self.title = first["text"] if explicit else "会话记录"
        self.goal = first.get("goal", "") if explicit else ""
        self.checks = first.get("checks", []) if explicit else []
        self.start = self.turn = first["turn"]
        self.start_ms = self.wall_ms = first["wall_ms"]
        self.ended = False
        self.source = source
        stamp = _wall(first).strftime("%Y%m%d_%H%M%S")
        name = re.sub(r'[<>:"/\\|?*\x00-\x1f]', "_", self.title)[:40]
        uid = hashlib.sha256(f"{source.name} {offset}".encode()).hexdigest()[:12]
        self.folder = source.parent / "测试记录" / f"{stamp}_{name}_{uid}"
        self.shots = self.folder / "游戏截图"
        self.shots.mkdir(parents=True, exist_ok=True)
        self.commands = deque(maxlen=30)
        self.history = {name: deque(maxlen=160) for name in PAGES}
        self.latest = {}
        self.previous = {}
        self.first_fire = {}
        self.evac_waves = set()
        self.evac_buildings = set()
        self.count = Counter()
        self.totals = Counter()
        self.perf = {}
        self.timings = _Timings()
        self.lineage = ""
        self.meals = ""
        self.juveniles = ""
        self.region = ""
        self.horde = ""
        self.transfers = ""
        self.values = {"turns": 0, "errors": 0, "timeouts": 0, "anomalies": 0}
        self.values.update(teleports=0, redirects=0, teleport_blocked=0, mismatches=0)
        self.values.update(safety_stops=0, safety_cleared=0, warnings=0, attacks=0, shots=0, spent=0, retreats=0)
        self.values.update(dict.fromkeys(HISTORY_METRICS, 0))
        self.last_action = None
        self.pending = {name: [] for name in (*FILES, "指令日志.txt", "游戏消息.txt", "错误记录.txt")}
        self.new = True
        self.dirty = True

    def _target(self, row):
        slot = row["slot"]
        self.latest[slot] = row
        prefix = slot + "."
        # A last known location is useful in the failure snapshot, but does not
        # establish that the same actor is there now.
        current = row.get("current", True)
        for field in TARGET_FIELDS:
            if current or field != "dead" or not self.values.get(prefix + "dead"):
                self.values.pop(prefix + field, None)
        # A fire marker is fixed. Its boundary crossing is observable even when
        # unloaded terrain prevents measuring the fire itself.
        if (current or row.get("type") == "fire") and "inside" in row:
            self.values[prefix + "inside"] = int(row["inside"])
            self.values.setdefault(prefix + "exited", 0)
            self.values.setdefault(prefix + "returned", 0)
            if not row["inside"]:
                self.values[prefix + "exited"] = 1
            elif self.values[prefix + "exited"]:
                self.values[prefix + "returned"] = 1
        if not current:
            return
        for field in TARGET_FIELDS:
            val = row.get(field)
            if isinstance(val, (float, int)) and not (field == "work" and val < 0):
                self.values[prefix + field] = int(val) if isinstance(val, bool) else val
        old = self.previous.get(slot, row)
        flags = {"fleeing": "fled", "asleep": "slept", "combat": "fought"}
        for field, event in flags.items():
            if field in row:
                self.values[prefix + event] = max(self.values.get(prefix + event, 0), int(row[field]))
        if "hp" in row:
            self.values.setdefault(prefix + "hurt", 0)
            if row["hp"] < old.get("hp", row["hp"]):
                self.values[prefix + "hurt"] = 1
        if "position" in row:
            self.values.setdefault(prefix + "moved", 0)
            if row["position"] != old.get("position", row["position"]):
                self.values[prefix + "moved"] = 1
        if "burning" in row:
            key = prefix + "burning_peak"
            self.values[key] = max(self.values.get(key, 0), row["burning"])
            initial = self.first_fire.setdefault(slot, row["burning"])
            self.values[prefix + "spread"] = int(self.values[key] > initial)
        self.previous[slot] = row

    def _simulation(self, row):
        phase = row["phase"]
        self.count[phase] += 1
        for field in ("gap", "overlap"):
            self.totals[field] += row.get(field, 0)
        self.totals[phase] += row.get("seconds", 0)
        for slot in row.get("slots", ""):
            prefix = slot + "."
            if phase in ("background", "catch_up", "resume"):
                self.totals[prefix + phase] += 1
                self.totals[prefix + phase + "_seconds"] += row.get("seconds", 0)
            for field in ("gap", "overlap"):
                self.totals[prefix + field] += row.get(field, 0)

    def _measure(self, key):
        if key in ("gap", "overlap"):
            return self.totals[key] if self.count["resume"] else None
        if key in ("background", "catch_up", "resume"):
            return self.count[key]
        if key in ("background_seconds", "catch_up_seconds"):
            return self.totals[key[:-len("_seconds")]]
        if "." in key:
            prefix, name = key.split(".")
            if prefix + ".exited" not in self.values and prefix not in self.previous:
                return None
            if name in ("gap", "overlap"):
                return self.totals[key] if self.totals[prefix + ".resume"] else None
            if name in ("background", "background_seconds", "catch_up", "catch_up_seconds", "resume"):
                return self.totals[key]
        return self.values.get(key)

    def _incident(self, row, line):
        self.values["anomalies"] += 1
        if row["kind"] in ("error", "timeout"):
            self.values[row["kind"] + "s"] += 1
        n = self.values["anomalies"]
        if row.get("seq"):
            line = f"报错 #{row['seq']}  {line}"
        lines = [f"异常 {n}  {line}", "近期操作", *self.commands, "最近的对象记录"]
        for slot, target in self.latest.items():
            state = target.get("text", "")
            fields = "  ".join(f"{label} {_text(target[key])}" for key, label in TARGET_FIELDS.items()
                               if key in target)
            lines.append(f"[{slot}] {_clock(target['turn'])}  {state}  {target.get('position', '')}  {fields}")
        shot = "无可用截图"
        if row.get("shot"):
            try:
                path = Path(row["shot"]).resolve()
                if (path.parent == self.source.parent and path.name.startswith("automation-")
                        and path.suffix.lower() == ".png" and path.is_file()):
                    dest = self.shots / f"异常_{n:04d}.png"
                    if not dest.exists():
                        shutil.copyfile(path, dest)
                    shot = "游戏截图/" + dest.name
            except OSError as exc:
                shot = f"截图归档失败  {exc}"
        lines.extend([shot, ""])
        self.pending["错误记录.txt"].append("\n".join(lines))
        self.history["异常记录"].append(f"{line}\n{shot}")

    def consume(self, row):
        kind = row["kind"]
        self.count[kind] += 1
        self.turn, self.wall_ms = row["turn"], row["wall_ms"]
        self.values["turns"] = self.turn - self.start
        wall = _wall(row).strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]
        game = _clock(self.turn)
        stamp = f"[{game}]  "
        line = f"{wall}  {stamp}{row.get('text', '')}"
        self.dirty = True
        if kind == "timing":
            sample = self.timings.add(row, game)
            self.pending["性能监控.csv"].append(
                [wall, self.turn, game, row.get("text", ""), *(sample.get(k, "") for k in TIMING_FIELDS)])
            return
        if kind == "horde":
            data = row["horde"]
            for field in HORDE_FIELDS:
                key = "horde_" + field
                # A new checkpoint may be unlocked or unavailable. Never reuse a stale balance.
                self.values.pop(key, None)
                if data.get("available") and isinstance(data.get(field), (float, int)):
                    self.values[key] = data[field]
            self.horde = f"尸群样区 {data['origin']}  ·  最近采样 {game}"
            if not data.get("available"):
                self.horde += "\n未加载完整样区，无法核对数量。"
            else:
                self.horde += (f"\n实体 {data['total']}  ·  预算 {data['budget']}  ·  重复身份 {data['duplicates']}"
                               f"\n泡内 {data['active']}  ·  泡外独立 {data['stored']}  ·  尸群成员 {data['members']}")
                if "density" in data:
                    self.horde += (f"\n密度图合计 {sum(data['density'])}  ·  泡内室内 {data['indoors']}"
                                   f"  ·  跨地块 {data['crossed']} 次")
                if "recovered" in data:
                    self.horde += (f"\n模拟迁入 {data['recovered']}  ·  待放置 {data['recovery_pending']}"
                                   f"  ·  恢复倍率 {data['recovery_rate']:g}")
                if data.get("locked"):
                    self.horde += f"\n实体差额 {data['balance']:+d}  ·  预算差额 {data['budget_balance']:+d}"
                    if data["balance"] or data["budget_balance"]:
                        self.horde += "  ·  待查"
            for name, records in (("尸群统计.csv", [data]), ("丧尸个体.csv", data.get("individuals", [])),
                                  ("尸群明细.csv", data.get("list", []))):
                for entry in records:
                    fields = dict(entry, origin=data["origin"])
                    self.pending[name].append([wall, self.turn, game, row.get("text", ""),
                                               *(fields.get(k, "") for k in FILES[name])])
            return
        if kind == "census":
            data = row["ecology"]
            self.region = regional_snapshot(data)
            if self.region:
                # The regional prey index and the live food inventory share the key "prey".
                fields = dict(data["region"], center=data.get("center", ""), local=data["local"],
                              sampled=data.get("sampled", ""))
                self.pending["区域生态.csv"].append(
                    [wall, self.turn, game, row.get("text", ""),
                     *(fields.get(k, "") for k in FILES["区域生态.csv"])])
            if data["local"]:
                self.lineage = generations(data["species"])
                self.meals = predator_meals(data["species"])
                self.juveniles = juveniles(data["species"])
                self.transfers = transfers(data["species"])
                for species in data["species"] or [{}]:
                    fields = {**data, **species}
                    self.pending["生态统计.csv"].append(
                        [wall, self.turn, game, row.get("text", ""),
                         *(fields.get(k, "") for k in FILES["生态统计.csv"])])
            return
        if kind in ("linked", "target", "environment", "combat", "travel", "remains", "history", "wilderness", "hazard", "simulation", "performance"):
            if kind == "target":
                self._target(row)
            if kind == "remains":
                key = row["slot"] + ".bodies"
                self.values[key] = self.values.get(key, 0) + 1
                stamp = f"[{game}]  （死亡于 {_clock(row['occurred'])}） "
            if kind == "travel":
                if row.get("stage") == "脱离":
                    self.values[row["slot"] + ".escaped"] = 1
                if row.get("fleeing"):
                    self.values["retreats"] += 1
                    self.values[row["slot"] + ".fled"] = 1
                self.values[row["slot"] + ".moved"] = 1
                stamp = f"[{_clock(row['occurred'])}] （{game} 处理） "
            if kind == "combat" and row.get("slot"):
                self.values[row["slot"] + ".fought"] = 1
                # One action is emitted consecutively for every matching marker.
                # Keep both source rows for auditing, but show and count one hit.
                action = row.get("action_id")
                if not action or action != self.last_action:
                    self.values["attacks"] += 1
                    if row.get("spent"):
                        self.values["shots"] += 1
                        self.values["spent"] += row["spent"]
                else:
                    stamp = None
                self.last_action = action
                if stamp and "occurred" in row:
                    stamp = (f"[{_clock(row['occurred'])}]  {row['stage']} 第 {row['round']} 轮"
                             f"（{game} 处理） ")
            if kind == "linked":
                name, page = "关联事件.csv", "后台模拟"
                if row["effect"] in LINKED:
                    self.values[row["effect"]] += 1
                if row["effect"] == "purified":
                    self.values["water_made"] += row["used"]
                if row["effect"] == "camp_meal":
                    self.values["camp_kcal"] += row["kcal"]
                if row["effect"] == "drink_source":
                    self.values["water_used"] += row["used"]
                stamp = f"[{_clock(row['occurred'])}] （{game} 处理） "
            elif kind == "hazard":
                name, page = "异常影响.csv", "后台模拟"
                self.values["hazard_events"] += 1
                self.values["fungal_tiles"] += row["count"]
            elif kind == "wilderness":
                name, page = "荒野变化.csv", "后台模拟"
                key = "wild_" + row["effect"]
                if key in HISTORY_METRICS:
                    self.values[key] += row["count"]
            elif kind == "history":
                name, page = "地点历史.csv", "后台模拟"
                if row["status"] == "applied":
                    self.values["history_sites"] += 1
                    if row.get("access"):
                        self.values["perimeter_sites"] += 1
                        self.values["perimeter_wear"] += len(row.get("wear", []))
                    for wave in row.get("evacuations", []):
                        if wave["status"] != "applied":
                            continue
                        key = (tuple(wave["origin"]), wave["minute"] // 1440)
                        self.evac_waves.add(key)
                        self.evac_buildings.add((key, tuple(row["anchor"])))
                        self.values["evac_removed"] += wave["removed"]
                    self.values["evac_waves"] = len(self.evac_waves)
                    self.values["evac_buildings"] = len(self.evac_buildings)
                    self.values["history_days"] = max(row["days"], self.values["history_days"])
                    for field in ("visits", "eligible", "removed", "broken", "opened", "moved"):
                        self.values["history_" + field] += row[field]
                else:
                    self.values["history_skipped"] += 1
            elif kind == "simulation":
                self._simulation(row)
                name, page = "后台模拟.csv", "后台模拟"
            elif kind == "performance":
                self.perf = row
                name, page = "性能记录.csv", "性能监测"
            else:
                name, page = "对象变化.csv", "跟踪对象"
            data = [PHASE.get(row.get(k), row.get(k)) if k == "phase" else row.get(k, "")
                    for k in FILES[name]]
            self.pending[name].append([wall, self.turn, game, row.get("text", ""), *data])
            if kind == "performance" and (row.get("processed") or row.get("backlog")):
                self.history[page].append(stamp + "处理 {processed} 区  ·  积压 {backlog} 区"
                                          "  ·  {ms:.3f} 毫秒".format(**row))
            elif kind != "performance" and stamp:
                self.history[page].append(stamp + row.get("text", ""))
        elif kind in ("error", "anomaly", "timeout"):
            self._incident(row, line)
        else:
            if kind == "note":
                outcome = row.get("status")
                if outcome in ("arrived", "redirected"):
                    self.values["teleports"] += 1
                    self.values["redirects"] += outcome == "redirected"
                elif outcome in ("blocked", "location_mismatch"):
                    self.values["teleport_blocked" if outcome == "blocked" else "mismatches"] += 1
                    self._incident(row, line)
            if kind == "end":
                self.ended = True
            if kind == "unwatch":
                slot = row.get("text", "")[:1]
                self.latest.pop(slot, None)
                self.previous.pop(slot, None)
                for key in TARGET_FIELDS:
                    self.values.pop(f"{slot}.{key}", None)
            action = f"{wall}  {stamp}{_describe(row)}"
            if kind in ("message", "safety"):
                self.pending["游戏消息.txt"].append(action)
                if kind == "message" and row.get("status") == "warning":
                    self.values["warnings"] += 1
                if kind == "safety":
                    if row.get("status") == "detected":
                        self.values["safety_stops"] += 1
                    elif row.get("status") == "cleared":
                        self.values["safety_cleared"] += 1
                    self.history["异常记录"].append(action)
            self.commands.append(action)
            self.pending["指令日志.txt"].append(action)

    def report(self):
        state = "已结束" if self.ended else "进行中"
        lines = [f"{self.title}  ·  {state}", self.goal,
                 f"游戏 {_clock(self.start)} → {_clock(self.turn)}  ·  推进 {self.values['turns']} 秒",
                 f"现实耗时 {(self.wall_ms - self.start_ms) / 1000:.2f} 秒"]
        results = []
        counts = Counter()
        checks = list(self.checks)
        if self.values["mismatches"] and "mismatches=0" not in checks:
            checks.append("mismatches=0")
        if self.values["teleport_blocked"] and not any(
                c.strip().startswith("teleport_blocked") for c in checks):
            checks.append("teleport_blocked=0")
        for condition in checks:
            match = CHECK.fullmatch(condition.strip())
            value, desired = None, condition
            if match:
                prefix, metric, op, threshold = match.groups()
                key = (prefix or "") + metric
                value = self._measure(key)
                tag = f"[{prefix[0]}] " if prefix else ""
                desired = f"{tag}{METRICS.get(metric, metric)} {op} {threshold}"
            if value is None:
                mark = "?"
                actual = "缺少有效记录"
            else:
                mark = "✓" if OPS[op](value, float(threshold)) else "✗"
                actual = f"实际 {value}"
            counts[mark] += 1
            results.append(f"{mark if self.ended else '…'}  {desired}  ·  {actual}")
        if not results:
            lines += ["未指定判定条件，仅记录观察结果。"]
        elif self.ended:
            lines += [f"通过 {counts['✓']} 项  ·  失败 {counts['✗']} 项  ·  未判定 {counts['?']} 项"]
        else:
            lines += ["测试结束后判定以下条件"]
        lines += [*results, "", self.sim_summary(), self.error_summary()]
        if self.timings.count:
            lines += ["", self.timings.summary()]
        lines += ["", "归档位置", str(self.folder)]
        return "\n".join(lines)

    def sim_summary(self):
        history = ""
        if self.count["history"]:
            history = ("地点历史  最长 {history_days} 天  ·  结算 {history_sites} 块  ·  跳过 {history_skipped} 块\n"
                       "来访 {history_visits} 次  ·  带走 {history_removed}/{history_eligible} 堆"
                       "  ·  破窗 {history_broken}  ·  开门 {history_opened}  ·  移位 {history_moved}\n").format(**self.values)
        if self.count["linked"]:
            history += ("循声出发 {listeners} 次  ·  接敌 {contacts} 次  ·  尸潮转向 {hordes} 次\n"
                        "避险移动 {evacuating} 步  ·  开门 {doors} 次  ·  入室 {sheltered} 次"
                        "  ·  受阻 {blocked} 次\n").format(**self.values)
        if self.values["perimeter_sites"]:
            history += "设施外围  核查 {perimeter_sites} 块  ·  磨损 {perimeter_wear} 格\n".format(**self.values)
        if self.values["npc_conflicts"] or self.values["monster_conflicts"]:
            history += "接敌记录  幸存者 {npc_conflicts} 条  ·  怪物 {monster_conflicts} 条\n".format(**self.values)
        if any(self.values[k] for k in ("departures", "migrating", "arrivals", "migration_blocked",
                                        "collected", "empty_search")):
            history += ("迁居 {departures} 次  ·  移动 {migrating} 步  ·  迁入 {arrivals} 次"
                        "  ·  受阻 {migration_blocked} 次\n"
                        "实际带走食品 {collected} 件  ·  搜寻未得 {empty_search} 次\n").format(**self.values)
        if any(self.values[k] for k in ("animal_spread", "animal_arrival", "animal_restock")):
            history += ("自然扩散 {animal_spread} 只  ·  区域迁入 {animal_arrival} 只"
                        "  ·  随机补充 {animal_restock} 只\n").format(**self.values)
        if any(self.values[k] for k in ("animal_migration", "animal_birth", "animal_mature")):
            history += ("缺粮迁徙 {animal_migration} 次  ·  出生 {animal_birth} 只"
                        "  ·  长成 {animal_mature} 只\n").format(**self.values)
        if self.values["animal_old_age"]:
            history += "全场动物自然死亡 {animal_old_age} 只\n".format(**self.values)
        if self.lineage:
            history += f"样区最近实点  {self.lineage}\n"
        if self.meals:
            history += f"样区最近实点  {self.meals}\n"
        if self.juveniles:
            history += f"样区最近实点  {self.juveniles}\n"
        if self.transfers:
            history += f"样区最近实点  {self.transfers}\n"
        if self.region:
            history += self.region + "\n"
        if self.horde:
            history += self.horde + "\n"
        if any(self.values[k] for k in ("animal_hungry", "animal_fed", "grazed", "animal_food",
                                        "scavenged", "hunted", "animal_starved")):
            history += ("动物觅食 {animal_hungry} 次  ·  吃草 {grazed} 次  ·  投喂或采食 {animal_fed} 次"
                        "  ·  取食 {animal_food} 份\n捕食成功 {hunted} 次  ·  啃食残骸 {scavenged} 次"
                        "  ·  饿死 {animal_starved} 只\n").format(**self.values)
        if any(self.values[k] for k in ("founded", "population", "abandoned", "raid", "camp_meal",
                                        "purified", "boarded")):
            history += ("据点成立 {founded} 处  ·  人员变更 {population} 次  ·  空置 {abandoned} 处"
                        "  ·  遇袭 {raid} 次\n净水产出 {water_made} 份  ·  封窗 {boarded} 扇"
                        "  ·  营地领粮 {camp_kcal} 千卡\n").format(**self.values)
        if self.values["supply_search"] or self.values["drink_source"]:
            history += ("补给搜寻 {supply_search} 次  ·  落空 {supply_empty} 次  ·  中断 {supply_blocked} 次\n"
                        "迁徙 {supply_trips} 次  ·  步行 {resettling} 格  ·  到达 {supply_arrivals} 次\n"
                        "带走瓶装水 {water_carried} 件  ·  饮水机用水 {water_used} 份\n").format(**self.values)
        if self.count["hazard"]:
            history += "异常影响 {hazard_events} 条  ·  真菌边缘 {fungal_tiles} 格\n".format(**self.values)
        if self.count["wilderness"]:
            history += ("荒野  踩踏 {wild_tracks} 格  ·  烧损 {wild_burned} 格  ·  原版烧迹 {wild_original} 格\n"
                        "恢复 {wild_recovered} 格  ·  取消 {wild_cancelled} 格  ·  动物避让 {wild_animal} 处\n").format(**self.values)
        if self.evac_waves:
            history += ("其中城镇撤离 {evac_waves} 波  ·  搜寻 {evac_buildings} 栋"
                        "  ·  带走 {evac_removed} 堆\n").format(**self.values)
        return history + (f"后台 {self.count['background']} 次  ·  补算 {self.count['catch_up']} 次\n"
                f"累计区域时间  后台 {self.totals['background']} 秒  ·  补算 {self.totals['catch_up']} 秒\n"
                f"已发现遗漏 {self.totals['gap']} 秒  ·  重复 {self.totals['overlap']} 秒")

    def error_summary(self):
        return (f"异常 {self.values['anomalies']} 项  ·  报错 {self.values['errors']} 项"
                f"  ·  超时 {self.values['timeouts']} 项\n"
                f"游戏警告 {self.values['warnings']} 条  ·  安全暂停 {self.values['safety_stops']} 次"
                f"  ·  自动解除 {self.values['safety_cleared']} 次")

    def pages(self):
        perf = "等待模拟性能样本"
        if self.perf:
            p = {key: self.perf.get(key, "—") for key in PERF_FIELDS}
            for key, digits in (("ms", 3), ("peak_ms", 3), ("memory_mb", 1), ("fps", 1)):
                if isinstance(p[key], (float, int)):
                    p[key] = f"{p[key]:.{digits}f}" if p[key] >= 0 else "—"
            perf = ("活跃 {active} 区  ·  到期 {due} 区  ·  积压 {backlog} 区\n"
                    "本轮处理 {processed} 区  ·  NPC {npcs}  ·  怪物 {monsters}\n"
                    "模拟 {ms} 毫秒  ·  峰值 {peak_ms} 毫秒\n"
                    "帧率 {fps}  ·  内存 {memory_mb} MB").format(**p)
        summary = {"跟踪对象": f"对象变化 {self.count['target']} 条  ·  环境 {self.count['environment']} 条"
                           f"  ·  攻击 {self.values['attacks']} 次，其中射击 {self.values['shots']} 次，耗弹 {self.values['spent']} 发",
                   "后台模拟": self.sim_summary(), "性能监测": perf, "异常记录": self.error_summary()}
        pages = {name: (head + "\n\n" + "\n".join(self.history[name]))[-60000:]
                 for name, head in summary.items()}
        pages["测试报告"] = self.report()
        pages["性能监控"] = self.timings.summary(detailed=True)
        return pages

    def flush(self):
        if not self.dirty:
            return
        for name, rows in self.pending.items():
            if not self.new and not rows:
                continue
            mode = "w" if self.new else "a"
            encoding = "utf-8-sig" if self.new and name in FILES else "utf-8"
            with (self.folder / name).open(mode, newline="", encoding=encoding) as output:
                if name in FILES:
                    writer = csv.writer(output)
                    if self.new:
                        writer.writerow(["现实时间", "游戏秒", "游戏时间", "事件", *FILES[name].values()])
                    for row in rows:
                        writer.writerow([_text(value) for value in row])
                else:
                    for line in rows:
                        output.write(line + "\n")
            rows.clear()
        report = self.folder / "测试报告.md"
        tmp = report.with_suffix(".tmp")
        tmp.write_text("# " + self.report().replace("\n", "  \n") + "\n", encoding="utf-8")
        tmp.replace(report)
        self.new = self.dirty = False


class Recorder:
    """Consume complete lines only. Rebuild derived files from the journal on reopening."""
    def __init__(self):
        self.source = self.case = None
        self.ambient = None
        self.offset = 0
        self.skipped = 0

    def timing_chart(self):
        """Detach the samples before handing them to the Tk thread."""
        source = self.ambient if self.ambient and self.ambient.timings.count else self.case
        if not source:
            return ()
        points = []
        for row in source.timings.recent:
            point = (row["total_ms"], row["sim_ms"])
            if "rest_ms" in row:
                other = 0 if row["bottleneck"] == ACTION_TIMES["sim_ms"] else row["bottleneck_ms"]
                point += (other, row.get("shifts", 0))
            points.append(point)
        return tuple(points)

    def _line(self, row, pos):
        # Keep the completed case visible until a new test or a separate incident.
        kind = row["kind"]
        if self.case and self.case.ended and kind not in ("start", "error", "anomaly", "timeout"):
            if self.ambient is None:
                self.ambient = _Case(self.source, row, pos)
            self.ambient.consume(row)
            return
        if not self.case or kind == "start" or self.case.ended:
            if self.ambient:
                self.ambient.flush()
                self.ambient = None
            if self.case:
                self.case.flush()
            self.case = _Case(self.source, row, pos)
        self.case.consume(row)

    def update(self, reply):
        source = reply.get("telemetry")
        if not source:
            return {name: "等待游戏发送测试记录。" for name in PAGES}
        try:
            path = Path(source).resolve()
            if path.suffix.lower() != ".jsonl":
                raise ValueError("记录文件扩展名无效")
            if path != self.source or path.stat().st_size < self.offset:
                self.__init__()
                self.source = path
            with path.open("rb") as journal:
                journal.seek(self.offset)
                for data in journal:
                    if not data.endswith(b"\n"):
                        break
                    try:
                        row = json.loads(data)
                        if not isinstance(row, dict):
                            raise ValueError()
                        self._line(row, self.offset)
                    except (ValueError, KeyError, TypeError, OverflowError):
                        self.skipped += 1
                    self.offset += len(data)
                    if self.case and sum(len(r) for r in self.case.pending.values()) >= 4096:
                        self.case.flush()
            if self.case:
                self.case.flush()
                if self.ambient:
                    self.ambient.flush()
                pages = self.case.pages()
                if self.ambient and self.ambient.timings.count:
                    # Resume live monitoring without changing the completed test or its CSV.
                    previous = pages["性能监控"]
                    pages["性能监控"] = self.ambient.timings.summary(detailed=True)
                    if self.case.timings.count:
                        pages["性能监控"] += f"\n\n上次测试  ·  {self.case.title}\n{previous}"
                if self.skipped:
                    message = f"警告  有 {self.skipped} 条无效记录，结果可能不完整。\n"
                    for name in ("测试报告", "异常记录"):
                        pages[name] = message + pages[name]
                return pages
            return {name: "等待首条完整测试记录。" for name in PAGES}
        except (OSError, ValueError) as exc:
            # Do not let e.g. Excel locking an export interrupt polling. Replay
            # the authoritative stream once the destination becomes writable.
            self.__init__()
            return {name: f"无法读写测试记录，稍后重试。\n{exc}" for name in PAGES}


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description="从已结束游戏的原始记录重新生成测试报告")
    parser.add_argument("journal", type=Path)
    args = parser.parse_args()
    if not args.journal.is_file():
        parser.error("找不到原始记录")
    recorder = Recorder()
    print(recorder.update({"telemetry": str(args.journal)})["测试报告"])
    raise SystemExit(int(not recorder.case or bool(recorder.skipped)))
