"""Independent, resizable Chinese command log for the CDDA test controller."""
import queue
import re
import threading
import tkinter as tk
from datetime import datetime
from math import lcm

from cdda_automation import request
from cdda_report import Recorder
import cdda_ecology


DIRECTIONS = dict(north="北", south="南", east="东", west="西",
                  northeast="东北", northwest="西北", southeast="东南", southwest="西南")
COMMANDS = dict(open="开门", close="关门", smash="砸击", examine="检查", pickup="拾取",
                inventory="打开物品栏", eat="进食", reload_weapon="装填武器", fire="射击",
                look="查看四周", map="打开地图", craft="打开制作菜单", sleep="尝试睡觉",
                autoattack="自动攻击", save="保存并返回主菜单", quicksave="快速保存",
                debug_scent="查看气味分布", debug_scent_type="查看气味类型",
                debug_temp="查看温度分布", debug_visibility="查看可见范围",
                debug_lighting="查看光照分布", debug_radiation="查看辐射分布")
COMMANDS["Debug Toggle hour timer"] = "切换每小时计时器"
MENU = dict(UP="向上", DOWN="向下", LEFT="向左", RIGHT="向右", CONFIRM="确认", QUIT="返回",
            NEXT_TAB="下一页签", PREV_TAB="上一页签", PAGE_UP="上翻页", PAGE_DOWN="下翻页",
            LEFTUP="左上", RIGHTUP="右上", LEFTDOWN="左下", RIGHTDOWN="右下")
STATUS = dict(pending="等待回执", sent="已发送", read="已读取", moved="位置已改变",
              waited="时间已推进", unchanged="位置未变", same_turn="时间未变",
              needs_input="需要选择", dispatched="已交给游戏", paused="已暂停，未执行",
              wrong_context="界面不符，未执行", unavailable="当前不可用", ended="游戏已结束",
              invalid="参数无效，未执行", safety_stop="安全提示未解除，已停止")
CONTROL = dict(pause="已暂停指令，仍可手动操作", resume="已恢复指令", ended="本局结束")
BG, CARD, LINE = "#12181c", "#1c282e", "#2b393e"
TEXT, MUTED, MINT, GOLD = "#e3ebe9", "#a1b1b5", "#79d7b8", "#eac78a"
FONT = "Microsoft YaHei UI"
PAGES = ("操作日志", "跟踪对象", "后台模拟", "后台负载", "异常记录", "测试报告", "地区信息", "生态统计", "性能监控", "尸群统计")
EMPTY = ("等待游戏指令", "标记对象后，这里会显示状态变化。", "等待区域离开泡泡或进行补算。",
         "等待下一次后台模拟采样。", "暂无异常记录", "开始测试后，这里会显示检查结果。", "等待地区信息。",
         "等待生态调查。测试案例中执行 ecology start 固定当前样区。", "等待游戏发送操作耗时样本。",
         "等待角色回到游戏并接收地表尸群统计。")
TOP_PAGES = ("性能监控", "尸群统计")
RED, SELECTED = "#ff9985", "#22413f"


def clock(turn):
    return f"{turn // 3600 % 24:02d}:{turn // 60 % 60:02d}:{turn % 60:02d}"


def target_lines(target, connected):
    t = target
    current = connected and t["current"]
    area = "泡泡内" if t["inside"] else "泡泡外"
    if t.get("type") == "npc" and t["inside"] and "active_npc" in t:
        area += " · " + ("已激活" if t["active_npc"] else "未激活")
    if not current:
        area = "上次记录"
    if t["type"] == "fire":
        stat = f"明火 {t['burning']} 格  ·  最高 {t['intensity']} 级" if t["burning"] else "区域无明火"
    else:
        part = "生命" if t["type"] == "monster" else "躯干"
        stat = "已死亡" if t["dead"] else f"{part} {t['hp']}/{t['max_hp']}"
        if "ammo" in t:
            stat += f"  ·  余弹 {t['ammo']}"
        if t.get("dead") and "died" in t:
            stat += "  ·  " + clock(t["died"])
        if t["work"] >= 0:
            stat += f"  ·  进度 {t['work']}%"
    x, y, z = t["position"]
    detail = f"{area}   ·   {t['distance']} 格   ·   ({x}, {y}, {z})   ·   {clock(t['confirmed'])}"
    if t.get("dead"):
        # The actor is gone. Its last sampled range may be the distance to
        # the departing player, not the current distance to any remains.
        detail = f"死亡位置   ·   ({x}, {y}, {z})"
    if t["type"] == "fire" and "furniture_lost" in t:
        detail += f"\n家具减少 {t['furniture_lost']} 件   ·   地形变化 {t['terrain_changed']} 格"
        if t.get("perishable"):
            detail += f"\n易腐物品 {t['perishable']} 件   ·   腐烂 {t['rotten']} 件"
            detail += f"   ·   最高腐烂度 {t['max_rot']}%"
    if not t.get("dead"):
        if t.get("diet"):
            detail += f"\n{t['diet']} · 饱腹 {t['fullness']}% · 储能 {t['reserve']}%"
            if "wild_meals" in t:
                detail += f" · 野采 {t['wild_meals']} 次"
                if "migrations" in t:
                    detail += f" · 缺粮迁徙 {t['migrations']} 次 · 产仔 {t.get('births', 0)} 只"
                    if t.get("small_prey"):
                        detail += f" · 小型猎物 {t['small_prey']} 份"
                if t.get("forage_limit") or t.get("regrowing") or t.get("regrown"):
                    detail += (f"\n本区草料 {t['forage_stock']}/{t['forage_limit']} 份"
                               f" · 越冬 {t.get('winter_store', 0)} 份"
                               f" · 恢复中 {t['regrowing']} 格 · 已恢复 {t['regrown']} 次")
        if t["type"] == "npc" and "sleepiness" in t:
            food = (f"饥饿 {t['hunger']} · 口渴 {t['thirst']}" if t["needs_food"] else "无需进食")
            detail += f"\n{food} · 困倦 {t['sleepiness']}"
        states = [title for k, title in (("asleep", "睡眠"), ("fleeing", "逃跑"),
                                         ("combat", "锁定敌人")) if t.get(k)]
        if states:
            detail += "\n" + "   ·   ".join(states)
    if t["type"] != "player":
        detail += f"\n区域后台 {t['background']} 次   ·   回来补算 {t['catch_up']} 次"
        if t["last_update"] >= 0:
            detail += "   ·   最近 " + clock(t["last_update"])
    color = GOLD if not current or t.get("dead") else MINT
    return stat, detail, color



def recovery_text(data):
    if "recovery_status" not in data:
        return []
    names = {"field": "旷野", "road": "公路", "forest": "森林", "center": "城市中心",
             "industrial": "工业区", "commercial": "商业区", "residential": "住宅区",
             "rural": "乡村", "protected": "保护区"}
    states = {"unvisited": "未到访，尚未开始统计", "disabled": "恢复已关闭",
              "full": "已达阈值", "protected": "地区不补充", "grace": "清理缓冲期",
              "budget": "等待原版预算兑现", "pending": "待进入样区结算",
              "blocked": "等待安全落点", "growing": "缓慢恢复"}
    area = names.get(data.get("recovery_area"), "未分类")
    status = states.get(data["recovery_status"], "状态未知")
    limit = data.get("recovery_limit", "—")
    lines = ["", f"模拟迁入  ·  {area}  ·  阈值 {limit}  ·  {data['recovery_rate']:g} 倍",
             f"已迁入 {data['recovered']}  ·  待放置 {data['recovery_pending']}  ·  {status}"]
    seconds = data["recovery_grace"] if data["recovery_status"] == "grace" else data["recovery_next"]
    if seconds > 0:
        days, sec = divmod(seconds, 86400)
        when = f"{days} 天 " if days else ""
        when += f"{sec//3600:02d}:{sec//60%60:02d}:{sec%60:02d}"
        if data["recovery_status"] == "grace":
            lines.append("缓冲剩余 " + when)
        else:
            lines.append(f"每天约 {data['recovery_daily']:.3g} 只  ·  下次预计 {when} 后")
    return lines


def density_text(data):
    cells = data.get("density", [])
    if len(cells) != 16:
        return []
    lines = ["", "区域密度图  ·  上北下南  ·  每格 24×24",
             "      A      B      C      D"]
    for i in range(4):
        lines.append(f" {i+1} " + " ".join(f"{n:^6d}" for n in cells[i*4:i*4+4]))
    if sum(cells) != data["total"]:
        lines.append("警告  密度图与实体数量不一致")
    lines.append(f"合计 {sum(cells)}  ·  最密 {max(cells)}  ·  泡内室内 {data['indoors']}")
    if data.get("locked"):
        lines.append(f"与锁定时相比，{data['changed_cells']}/16 格数量变化")
    lines += [f"累计重新分布  ·  零散 {data['scattered']}  ·  小群成员 {data['clustered']}",
              f"跨格 {data['crossed']}  ·  成群 {data['clusters']} 次  ·  保留原位 {data['held']}", ""]
    return lines


def horde_text(data):
    """Show census totals, never extrapolating from the capped list of examples."""
    if not data:
        return ""
    x, y, _ = data["origin"]
    width = data["width"]
    area = f"范围  ({x}, {y}) 至 ({x+width-1}, {y+width-1})  ·  地表 {width}×{width} 格"
    mode = "已锁定样区" if data.get("locked") else "跟随玩家"
    lines = [f"尸群统计  ·  {mode}  ·  {clock(data['turn'])}", area]
    if not data.get("available"):
        return "\n".join(lines + ["未加载完整样区，暂不统计。缺失数据不视为零。"])
    lines += [
        "  ".join(filter(None, (data.get("city"), data.get("terrain")))),
        f"实体合计 {data['total']}  ·  其中尸群成员 {data['members']}",
        f"泡内 {data['active']}  ·  泡外独立 {data['stored']}  ·  游荡群 {data['groups']}",
        f"生成预算 {data['budget']}  ·  单列，不计入实体",
    ]
    lines += density_text(data)
    if "initial_total" in data:
        rate = f"{data['clearance']:.1f}%" if "clearance" in data else "—"
        lines.append(f"首次实体 {data['initial_total']}  ·  已知清除率 {rate}")
    lines.append(f"已有身份 {data['identified']}  ·  重复 {data['duplicates']}")
    lines += recovery_text(data)
    if data["duplicates"]:
        lines.append("警告  样区内发现重复身份，请核查交接记录。")
    if data.get("locked"):
        lines += ["", f"基线核对  ·  已过 {data['elapsed']} 秒",
                  f"期初实体 {data['baseline']}  ·  变化 {data['delta']:+d}  ·  期初预算 {data['baseline_budget']}"]
        residual = f"实体差额 {data['balance']:+d}  ·  预算差额 {data['budget_balance']:+d}"
        if data["balance"] or data["budget_balance"]:
            lines += ["待查  " + residual, "  检查原版生成点、复活和未记录的转移。"]
        else:
            lines.append("已核对收支  ·  " + residual)
    else:
        lines.append("使用 horde start 锁定区域，核对离场前后收支。")

    lines += ["", f"离场行动  ·  有离场记录 {data['departed']}",
              f"追踪期 {data['pursuing']}  ·  搜索期 {data['searching']}  ·  已过保护期 {data['eligible']}",
              "", "区域累计  ·  自有记录起",
              f"离场移动 {data['moves']} 步  ·  死亡 {data['deaths']}  ·  实体化 {data['realized']}",
              f"实体迁入 {data['incoming']}  ·  迁出 {data['outgoing']}  ·  复活 {data.get('revivals', 0)}",
              f"预算转入 {data['budget_in']}  ·  转出 {data['budget_out']}  ·  消耗 {data['spent']}"]

    groups = data.get("list", [])
    if groups:
        lines += ["", f"游荡尸群  ·  列出 {len(groups)}/{data['groups']} 群  ·  子地图坐标"]
        for group in groups:
            behavior = {"city": "返回城镇", "roam": "游荡", "none": "未定"}.get(group["behavior"], "其他")
            lines += [f"{behavior}  ·  成员 {group['members']}  ·  预算 {group['budget']}  ·  兴趣 {group['interest']}",
                      f"  {tuple(group['pos'][:2])} → {tuple(group['target'][:2])}"]
            if group.get("uids"):
                lines.append("  成员身份  " + "、".join(group["uids"]))
    individuals = data.get("individuals", [])
    if individuals:
        lines += ["", f"独立个体  ·  列出 {len(individuals)}/{data['active']+data['stored']} 只  ·  游戏格坐标"]
        for mon in individuals:
            state = "泡内" if mon["state"] == "active" else "泡外"
            if mon["age"] >= 0:
                state += f" {mon['age']} 秒"
            uid = f"  #{mon['uid']}" if mon.get("uid") else ""
            target = f" → {tuple(mon['target'][:2])}" if "target" in mon else ""
            lines += [f"{mon.get('name') or mon['id']}{uid}  ·  {state}  ·  生命 {mon['hp']}",
                      f"  {tuple(mon['pos'][:2])}{target}"]
    return "\n".join(lines)


def region_text(r):
    if not r:
        return "等待角色进入地图。菜单和对话期间不推测所在地区。"
    names = {"home": "住宅", "grocery": "超市", "warehouse": "仓库", "forest": "林地",
             "field": "原野", "road": "道路", "wetland": "湿地", "water": "水域",
             "facility": "设施", "settlement": "聚落", "farm": "农场", "anomaly": "异常地区"}
    methods = {"explicit": "专用配置", "inherited": "地形继承", "inferred": "属性推断"}
    guards = {"readonly": "只读分类", "special": "特殊地点保护", "level": "非地表楼层",
              "unloaded": "地图尚未载入", "sensitive": "异常或剧情保护", "override": "模组覆盖待适配",
              "extra": "地图额外事件保护", "unknown": "未识别，保留原状", "conflict": "规则冲突，保留原状"}
    statuses = {"pending": "等待首次接触", "start": "出生点保护", "changed": "现场已改变",
                "occupied": "已有居民", "disabled": "初访时模拟关闭", "protected": "规则或保护范围变更",
                "unknown": "生成依据不足", "applied": "已结算，重访不重复处理"}
    def coords(k):
        return "(" + ", ".join(map(str, r.get(k, []))) + ")"
    def mod(k):
        value = r.get(k)
        return "原版" if value == "dda" else value or "未知"
    def allowed(fields):
        return "、".join(label for key, label in fields if r.get(key)) or "无"
    if not r.get("terrain"):
        return "当前地区尚未载入。"
    status = r.get("status")
    guard = guards.get(r.get("guard"))
    city = r.get("city") or r.get("city_key") or "城镇范围外"
    facilities = {"hospital_front": "医院临街区", "military_front": "军营外围",
                  "industrial_front": "工业区入口", "underground_entry": "地下入口",
                  "protected_facility": "设施保护区"}
    label = {**facilities, "roadside_gas": "沿路加油站", "roadside_farm": "沿路农舍"}.get(
        r.get("profile"), names.get(r.get("base"), "未知类型"))
    lines = [f"{r['name']}  ·  {label}  ·  有效历史 {r['age']} 天",
             f"地块 {coords('pos')}    建筑原点 {coords('anchor')}",
             f"{city}    街区 {coords('block')}    区域 {coords('sector')}",
             f"地形 {r['terrain']}  ·  来源 {mod('source')}",
             f"{methods.get(r.get('method'), '未识别')}  ·  {r.get('profile') or '无配置'}  ·  {mod('profile_source')}"]
    if r.get("special"):
        lines.append("特殊地点  " + r["special"])
    if r.get("extra") or r.get("anomaly"):
        lines.append("… 异常或额外事件  " + "  ".join(filter(None, (r.get("anomaly"), r.get("extra")))))
    hazards = r.get("hazards", [])
    edge = r.get("hazard_edge")
    if hazards or edge:
        kinds = {"portal": "传送门", "rift": "短时裂隙", "fungal": "真菌地表",
                 "fungal_zone": "真菌事件（未确认菌床）", "conflict": "重叠异常，保留原状",
                 "triffid": "三尖树", "ants": "蚁巢", "mi-go": "米戈", "nether": "异界", "crater": "陨坑"}
        lines += ["", "异常影响  ·  " + ("允许真菌边缘变化" if r.get("fungal_enabled") else "仅观察外围")]
        for h in hazards:
            here = h["pos"] == r["pos"]
            active = h["since"] <= r["hazard_now"] and (h["until"] < 0 or r["hazard_now"] < h["until"])
            state = "人流避让" if active and r["hazard_enabled"] else "当前不避让"
            if not active and h["until"] >= 0:
                state = f"第 {h['until'] // 1440} 天封闭或到期"
            where = "本地" if here else "邻区"
            lines.append(f"{where} {tuple(h['pos'][:2])}  {kinds.get(h['kind'], h['kind'])}  ·  {state}")
            lines.append(f"有效第 {h['since'] // 1440} 天确认" + ("  ·  核心保护" if here else ""))
        if edge:
            lines.append(f"{edge['result']}  ·  第 {edge['minute'] // 1440} 天  ·  改变 {len(edge['marks'])} 格")
            if edge["marks"]:
                lines.append("地块内坐标  " + "、".join(f"({i % 24},{i // 24})" for i in edge["marks"]))
    lines += ["", "首访历史  ·  " + statuses.get(status, "无可追溯记录")]
    if status == "applied":
        lines.append(f"✓ 第 {r['days']} 天结算  ·  来访 {r['visits']} 次  ·  带走 {r['removed']}/{r['eligible']} 堆")
        if r.get("last_visit", -1) >= 0:
            lines.append(f"最近来访  有效第 {r['last_visit']} 天")
    if r.get("profile") in facilities:
        routes = {"road": "临路通道可达", "exit": "已核实下行入口",
                  "no_road": "没有可核实的临路通道", "sealed": "外围封闭",
                  "no_exit": "未找到可达下行入口", "diverted": "因异常绕行"}
        if not r.get("perimeter_enabled", True):
            lines.append("设施外围模拟已关闭")
        if r.get("access"):
            worn = r.get("wear", [])
            lines += ["", "外围活动  ·  " + routes.get(r["access"], "通行待核实"),
                      f"开门 {r['opened']} 处  ·  草地磨损 {len(worn)} 格"]
            if worn:
                lines.append("地块内坐标  " + "、".join(f"({i % 24},{i // 24})" for i in worn))
        lines.append("保护内区、受控库存和出入口")
    if not r.get("town_enabled", True):
        lines.append("… 城镇撤离模拟已关闭")
    for wave in r.get("evacuations", []):
        def point(p):
            return f"({p[0]}, {p[1]})"
        def directions(mask):
            return "、".join(d for i, d in enumerate("北东南西") if mask & (1 << i))
        day, minutes = divmod(wave["minute"], 1440)
        status = {"early": "玩家先到，取消", "interrupted": "通路或入口变化，取消",
                  "quota": "本分区无额度", "applied": "已结算"}.get(wave["status"], "待核实")
        lines += ["", f"城镇撤离 · 推演  {point(wave['origin'])} 出发  ·  {status}",
                  f"第 {day} 天出发后 {minutes} 分钟  ·  本格带走 {wave['removed']} 堆，上限 {wave['limit']} 堆",
                  f"全镇分配 {len(wave.get('stops', []))}/4 次搜索  ·  失效 {wave.get('expired', 0)} 次"]
        if wave.get("blocked"):
            lines.append(f"路线中断  {directions(wave['blocked'])}  ·  途中发现  {directions(wave.get('late', 0)) or '无'}")
        for stop in wave.get("stops", []):
            current = stop["anchor"] == r.get("anchor")
            delay = f"（含折返 {stop['delay']} 分钟）" if stop["delay"] else ""
            lines.append(f"{'本楼' if current else '计划'}  {point(stop['entrance'])}  ·  +{stop['minutes']} 分钟{delay}")
            if current:
                lines.append("沿路  " + " → ".join(point(p) for p in stop["path"]))
    wild = r.get("wild")
    if wild:
        habitats = {"forest": "林地", "forest_thick": "密林", "forest_trail": "林间小径",
                    "wetland": "湿地", "shore": "河湖岸", "farm": "农田边缘",
                    "cliff": "山崖边缘", "field": "原野"}
        lines += ["", "荒野变化  ·  " + habitats.get(wild["habitat"], "原地形已变")]
        if not wild["enabled"]:
            lines.append("荒野模拟已关闭")
        if wild.get("pending"):
            lines.append("已记录生成状态，等待首次接触")
        elif wild.get("source"):
            src = wild["source"]
            day, minute = divmod(wild["minute"], 1440)
            if src == "traffic":
                origin, road = wild["origin"][:2], wild["road"][:2]
                lines.append(f"撤离人流推演  城心 {tuple(origin)} → 途经 {tuple(road)}")
            else:
                lines.append("已确认  " + ("泡泡外明火烧损" if src == "fire" else "原版烧迹"))
            lines.append(f"有效第 {day} 天 +{minute} 分钟  ·  踩踏 {wild['tracks']} 格  ·  烧迹 {wild['burned']} 格")
            lines.append(f"已恢复 {wild['recovered']} 格  ·  待恢复 {wild['remaining']} 格  ·  取消 {wild['cancelled']} 格")
            lines.append(f"动物生成点避让 {wild['animals']} 处")
            if wild["marks"]:
                marks = "、".join(f"({x},{y})" for x, y, *_ in wild["marks"][:4])
                lines.append(f"地块内坐标  {marks}" + (" 等" if len(wild["marks"]) > 4 else ""))
        else:
            lines.append("未记录踩踏或烧损")
        lines.append("踩踏 7 天后消退，烧迹满 90 天且非冬季时回访复查")
    if r.get("legacy"):
        lines.append("… 旧版记录，保留已发生的结果")
    lines.append(f"已登记地块  建筑 {r.get('building_sites', 0)}  /  街区 {r['block_sites']}  /  "
                 f"区域 {r['sector_sites']}  /  城镇 {r['city_sites']}")
    if not r["enabled"]:
        lines.append("… 世界已关闭远处模拟")
    if wild:
        lines.append("保留作物、设施和玩家改动" if wild["habitat"] else "现场改变，停止恢复")
    elif guard:
        lines.append("… " + guard + "，不追加初访变化")
    elif r.get("profile") in facilities:
        lines.append("外围限定  " + ("普通食品、普通门与草地" if r.get("loot") else "仅通行与草地"))
    else:
        events = allowed([("loot", "搜寻"), ("doors", "开门"), ("windows", "破窗"), ("movement", "生成点移动")])
        lines.append("首访规则允许  " + events)
    if r.get("base") not in ("unknown", "anomaly"):
        lines += ["", "地区属性  ·  规则评分，非现场库存",
                  f"物资 {r['resources']}    人类活动 {r['activity']}    防御 {r['defense']}",
                  f"可燃性 {r['flammability']}    自然恢复 {r['recovery']}    动物活动 {r['animals']}"]
    future = allowed([("fire", "历史火灾"), ("migration", "迁居"), ("conflict", "阵营冲突"),
                      ("settlement", "定居")])
    if future != "无":
        lines.append("… 仅配置，尚未执行  " + future)
    lines.append("保护  任务物品、唯一角色和玩家改动")
    return "\n".join(lines)


def describe(label):
    kind, _, arg = label.partition(":")
    if kind == "do":
        return COMMANDS.get(arg, MENU.get(arg, arg))
    if kind == "choose":
        return "选择 " + arg if arg else "核对列表选项"
    if kind == "hazard":
        mode, _, point = arg.partition(":")
        return {"portal": "放置测试传送门", "fungal": "放置测试真菌", "clear": "清除测试源头"}.get(mode, "核对异常") + " " + point
    if kind == "encounter":
        mode, _, point = arg.partition(":")
        return {"gunfire": "布置守卫、近敌与远处丧尸", "fire": "布置火场、居民和避险小屋",
                "duel": "布置敌对商队守卫和劫掠者", "monsters": "布置丧尸和三尖树",
                "zombies": "布置 3 只丧尸，向东追踪声源或原目标",
                "pasture": "布置家兔与一格可食牧草",
                "feed": "布置鸡与有限饲料",
                "hunt": "布置狼和野兔",
                "fasting": "布置无食物的兔舍",
                "wild": "在开放草地放置野兔",
                "migration": "设置无草通道，观察野兔跨区寻找草场",
                "colony": "在同一片草地放置两只成年野兔",
                "spread": "让测试样地两只野兔死亡，在邻区布置三只成年野兔",
                "immigrate": "让测试样地两只野兔死亡，在隔区布置两只松鼠",
                "reseed": "让测试样地两只野兔死亡，不额外布置迁入来源",
                "predator": "放置一只自由觅食的野狼",
                "penned": "围栏内放置无食物的野兔",
                "settlement": "布置两名幸存者、待净化的水、药片和封窗材料",
                "resupply": "布置缺水居民、食品、瓶装水和远处饮水机",
                "survival": "布置受伤居民、两份净水和小屋食品",
                "home": "布置居民、小屋和两枚苹果"}.get(mode, "查看遭遇") + " " + point
    if kind == "wildfire":
        mode, _, point = arg.partition(":")
        return {"inspect": "选择测试草地", "ignite": "点燃草地", "extinguish": "扑灭火源"}.get(mode, "查看火场") + " " + point
    if kind == "screen":
        return "查看游戏画面"
    if kind == "text":
        return "在输入框中填写文字"
    if kind == "gamepad":
        return "手柄输入 " + arg
    if kind == "mouse":
        name, _, pos = arg.partition(":")
        mouse = {"MOUSE_LEFT": "松开左键", "MOUSE_LEFT_PRESSED": "按下左键",
                 "MOUSE_RIGHT": "松开右键", "MOUSE_RIGHT_PRESSED": "按下右键",
                 "MOUSE_MOVE": "移动指针", "SCROLL_UP": "向上滚动", "SCROLL_DOWN": "向下滚动",
                 "MOUSE_BACK": "松开后退键", "MOUSE_BACK_PRESSED": "按下后退键",
                 "MOUSE_FORWARD": "松开前进键", "MOUSE_FORWARD_PRESSED": "按下前进键"}
        return mouse.get(name, "鼠标操作") + (" (" + pos + ")" if pos else "")
    if kind == "debug":
        return "本次运行忽略同一处报错" if arg == "ignore" else "跳过这一次报错"
    if kind == "move":
        return "向" + DIRECTIONS.get(arg, "") + "走一格"
    if kind == "key":
        return "按下 " + ("空格" if arg == " " else arg)
    if kind == "command":
        return COMMANDS.get(arg, "操作")
    if kind == "menu":
        return "菜单 · " + MENU.get(arg, "选择")
    return {"wait": "等待一回合", "state": "查看当前状态",
            "region": "查看地区信息", "observe": "查看可见生物"}.get(kind, "操作")


def error_summary(text):
    """Keep the original diagnostic beneath a short explanation when known."""
    duplicate = re.search(r"submap (\([\d, -]+\)) was already loaded", text)
    if duplicate:
        return f"子地图 {duplicate[1]} 重复加载"
    missing = re.search(r"did not contain the expected submap (\([\d, -]+\))", text)
    if missing:
        return f"存档中缺少子地图 {missing[1]}"
    return ""


def draw_timings(canvas, samples):
    """Last 100 samples on one scale. Input contains no unmeasured durations."""
    canvas.delete("all")
    if not samples:
        return
    width, height = canvas.winfo_width(), canvas.winfo_height()
    if width < 100 or height < 60:
        return
    detailed = any(len(point) == 4 for point in samples)
    peak = max(point[0] for point in samples)
    ceiling = max(peak, 0.001)
    blue = "#86bdff"
    if detailed:
        # Keep the legend compact even on the narrowest supported window.
        for x, color, label in ((.11, MUTED, "总计"), (.31, MINT, "模拟"),
                                (.59, GOLD, "其他主耗时"), (.88, blue, "● 跨界")):
            canvas.create_text(round(width * x), 15, fill=color, font=(FONT, 9), text=label)
    else:
        canvas.create_text(10, 15, anchor="w", fill=MUTED, font=(FONT, 9),
                           text=f"总计 {samples[-1][0]:.2f}")
        canvas.create_text(width // 2, 15, anchor="center", fill=MINT, font=(FONT, 9),
                           text=f"模拟 {samples[-1][1]:.2f}")
        canvas.create_text(width - 10, 15, anchor="e", fill=TEXT, font=(FONT, 9),
                           text=f"峰值 {peak:.2f}")
    base = height - (14 if detailed else 9)
    scale = (base - 32) / ceiling
    dx = (width - 20) / max(len(samples), 10)
    canvas.create_line(10, base, width - 10, base, fill=LINE)
    for index, point in enumerate(samples):
        total, sim = point[:2]
        x = width - 10 - (len(samples) - index - .5) * dx
        stroke = max(1, int(dx * .76))
        for value, color in ((total, MUTED), (sim, MINT)):
            if value > 0:
                canvas.create_line(x, base, x, base - value * scale, fill=color,
                                   width=stroke)
        if len(point) == 4:
            other, shifts = point[2:]
            if other:
                top = base - total * scale
                canvas.create_line(x, top, x, top + other * scale, fill=GOLD, width=stroke)
            if shifts:
                canvas.create_oval(x - 1.5, base + 4, x + 1.5, base + 7, fill=blue, outline="")
    if peak > 16:
        y = base - 16 * scale
        canvas.create_line(10, y, width - 10, y, fill=GOLD, dash=(3, 4))
        canvas.create_text(10, y, anchor="w", text="16", fill=GOLD, font=("Consolas", 9))


class LogWindow:
    def __init__(self, root, port):
        self.root = root
        self.port = port
        self.session = ""
        self.cursor = 0
        self.paused = False
        self.busy = False
        self.timer = None
        self.responses = queue.Queue()
        self.rows = []
        self.recorder = Recorder()
        self.pages = {}
        self.archive_error = ""
        self.page = 0
        self.scroll_positions = {}
        self.follow = True
        self.content = None
        root.title("CDDA  ·  指令日志")
        root.geometry("590x700")
        root.minsize(380, 400)
        root.configure(bg=BG)
        header = tk.Frame(root, bg=BG)
        header.pack(fill="x", padx=16, pady=(12, 9))
        tk.Label(header, bg=BG, fg=TEXT, text="指令日志",
                 font=(FONT, 14, "bold")).pack(side="left")
        self.game_time = tk.Label(header, bg=BG, fg=MINT, font=("Consolas", 12, "bold"))
        self.game_time.pack(side="left", padx=12)
        self.status = tk.Label(header, bg=BG, fg=MUTED, text="等待连接", font=(FONT, 10))
        self.status.pack(side="right")
        card = tk.Frame(root, bg=CARD)
        card.pack(fill="x", padx=16)
        tk.Frame(card, width=3, bg=MINT).pack(side="left", fill="y")
        tk.Label(card, text="当前计划", bg=CARD, fg=MINT,
                 font=(FONT, 9, "bold")).pack(anchor="w", padx=12, pady=(7, 0))
        self.plan = tk.Label(card, text="等待新计划", bg=CARD, fg=TEXT,
                             font=(FONT, 11), anchor="w", justify="left", wraplength=400)
        self.plan.pack(fill="x", padx=12, pady=(0, 9))
        card.bind("<Configure>", lambda e: self.plan.configure(wraplength=max(240, e.width - 32)))

        self.targets = []
        self.connected = False
        self.panel = tk.Frame(root, bg=BG)
        self.panel.pack(fill="x", padx=14)
        self.blocks = {}
        self.alert = tk.Frame(root, bg=CARD)
        self.error_label = tk.Label(self.alert, bg=CARD, fg=GOLD, font=(FONT, 10, "bold"))
        self.error_label.pack(side="left", padx=8)
        self.error_buttons = []
        for title, mode in (("忽略同一处", "ignore"), ("仅本次继续", "continue")):
            button = tk.Button(self.alert, text=title, bg=LINE, fg=TEXT, relief="flat",
                               font=(FONT, 10), padx=6, pady=4)
            button.pack(side="right", padx=4, pady=5)
            self.error_buttons.append((button, mode))
        bar = tk.Frame(root, bg=CARD)
        bar.pack(side="bottom", fill="x")
        self.pin = tk.BooleanVar()
        tk.Checkbutton(bar, text="窗口置顶", variable=self.pin, fg=MUTED, bg=CARD,
                       activebackground=CARD, activeforeground=TEXT, selectcolor=BG,
                       command=lambda: root.attributes("-topmost", self.pin.get()),
                       font=(FONT, 10)).pack(side="left", padx=12)
        self.toggle = tk.Button(bar, text="暂停指令", command=self.toggle_pause,
                                bg=LINE, fg=TEXT, activebackground=MINT, relief="flat",
                                padx=12, pady=4, state="disabled", font=(FONT, 10))
        self.toggle.pack(side="right", padx=16, pady=10)
        tk.Button(bar, text="回到最新", bg=CARD, fg=MINT, activebackground=CARD,
                  activeforeground=TEXT, relief="flat", font=(FONT, 10),
                  command=self.latest).pack(side="right")
        self.tabs = tk.Frame(root, bg=LINE)
        self.tabs.pack(fill="x", padx=16, pady=(10, 0))
        self.buttons = []
        for index, title in enumerate(PAGES):
            button = tk.Button(self.tabs, text=title, font=(FONT, 10, "bold"), padx=0, pady=7,
                               relief="flat", borderwidth=0, highlightthickness=0, cursor="hand2",
                               activebackground=SELECTED, activeforeground=MINT,
                               command=lambda n=index: self.select_page(n))
            self.buttons.append(button)
            root.bind(f"<Control-Key-{(index+1) % 10}>", lambda event, n=index: self.select_page(n))
        self.tab_width = max(btn.winfo_reqwidth() for btn in self.buttons) + 10
        self.tab_rows = 0
        self.tabs.bind("<Configure>", lambda event: self.layout_tabs(event.width))
        self.layout_tabs(558)
        self.highlight_tab()
        frame = tk.Frame(root, bg=BG)
        self.log_frame = frame
        frame.pack(fill="both", expand=True, padx=(16, 8), pady=8)
        scroll = tk.Scrollbar(frame, width=10)
        scroll.pack(side="right", fill="y")
        self.log = tk.Text(frame, wrap="char", bg=BG, fg=TEXT, state="disabled", relief="flat",
                           font=(FONT, 11), highlightthickness=0, spacing1=5, spacing3=5,
                           yscrollcommand=scroll.set, selectbackground=LINE, cursor="arrow")
        self.log.pack(side="left", fill="both", expand=True)
        self.chart = None
        self.survey = None
        self.timings = ()
        self.log.bind("<Configure>", self.resize_log)
        for event in ("<MouseWheel>", "<Button-4>", "<Button-5>", "<KeyRelease>"):
            self.log.bind(event, lambda e: self.root.after_idle(self.check_scroll))
        scroll.configure(command=self.scroll)
        for tag, color in dict(plan=MINT, note=GOLD, normal=TEXT, muted=MUTED, warn=GOLD).items():
            self.log.tag_configure(tag, foreground=color)
        self.log.tag_configure("axis", foreground=MUTED, font=("Consolas", 10))
        for level, color in enumerate(("#233037", "#155b55", "#266140", "#84561c", "#a23b30")):
            self.log.tag_configure(f"density{level}", background=color, foreground="#ffffff",
                                   font=("Consolas", 10, "bold"), spacing1=1, spacing3=1)
        self.log.tag_configure("number", foreground=MUTED, font=(FONT, 10))
        self.log.tag_configure("error", foreground=RED, font=(FONT, 10, "bold"))
        self.log.tag_configure("heading", foreground=MINT, font=(FONT, 11, "bold"), spacing1=10)
        self.log.tag_configure("stamp", foreground=MUTED, font=("Consolas", 10))
        self.render_page()
        self.poll()
        root.after(50, self.drain)

    def check_scroll(self):
        top, bottom = self.log.yview()
        self.follow = top <= .005 if self.page_name in TOP_PAGES else bottom >= .995

    def scroll(self, *args):
        self.log.yview(*args)
        self.check_scroll()

    def follow_tail(self):
        if self.follow:
            self.log.yview_moveto(0.0 if self.page_name in TOP_PAGES else 1.0)

    def latest(self):
        self.follow = True
        self.follow_tail()

    @property
    def page_name(self):
        return PAGES[self.page]

    def layout_tabs(self, width):
        capacity = max(1, width // self.tab_width)
        rows = (len(self.buttons) + capacity - 1) // capacity
        if self.tab_rows == rows:
            return
        self.tab_rows = rows
        # Balance the rows (e.g. 4 + 3) and let each row use the full width.
        size, extra = divmod(len(self.buttons), rows)
        counts = [size + (row < extra) for row in range(rows)]
        columns = lcm(*counts)
        # Tk still reserves space for zero-weight columns in a uniform group.
        for i in range(max(columns, self.tabs.grid_size()[0])):
            active = i < columns
            self.tabs.columnconfigure(i, weight=int(active), uniform="nav" if active else "")
        buttons = iter(self.buttons)
        for row, count in enumerate(counts):
            span = columns // count
            for col in range(count):
                next(buttons).grid(row=row, column=col * span, columnspan=span, sticky="ew")
        self.update_minimum_size()

    def highlight_tab(self):
        for i, btn in enumerate(self.buttons):
            btn.configure(bg=SELECTED if i == self.page else CARD,
                          fg=MINT if i == self.page else MUTED)

    def select_page(self, index):
        if not 0 <= index < len(PAGES):
            raise ValueError("页签编号无效")
        if index != self.page:
            self.scroll_positions[self.page] = (self.follow, self.log.yview()[0])
            self.page = index
            self.highlight_tab()
            self.follow, top = self.scroll_positions.get(index, (self.page_name in ("操作日志", *TOP_PAGES), 0.0))
            self.render_page(top)

    def control(self, operation, a, b):
        root = self.root
        if operation in ("pin", "unpin"):
            self.pin.set(operation == "pin")
            root.attributes("-topmost", self.pin.get())
        elif operation == "move":
            root.geometry(f"+{a}+{b}")
        elif operation == "resize":
            root.geometry(f"{a}x{b}")
        elif operation == "scroll":
            self.scroll("scroll", a, "units")
        elif operation == "latest":
            self.latest()
        elif operation == "tab":
            self.select_page(a - 1)
        elif operation == "minimize":
            root.iconify()
        elif operation == "restore":
            root.deiconify()
        root.update_idletasks()
        return "  ·  ".join((root.geometry(), "最小化" if root.state() == "iconic" else "已显示",
                            "已置顶" if self.pin.get() else "未置顶",
                            "跟随最新" if self.follow else "查看历史", self.page_name))

    def target_summary(self):
        for target in self.targets:
            stat, detail, _ = target_lines(target, self.connected)
            yield f"[{target['slot']}] {target['label']}  {stat}    {detail}"

    def render_targets(self, targets, connected=True):
        if self.targets == targets and self.connected == connected:
            return
        self.targets = targets
        self.connected = connected
        slots = [item["slot"] for item in targets]
        if list(self.blocks) != slots:
            for child in self.panel.winfo_children():
                child.destroy()
            self.blocks.clear()
            for slot in slots:
                row = tk.Frame(self.panel, bg=CARD, cursor="hand2")
                row.pack(fill="x", padx=2, pady=(4, 0))
                badge = tk.Label(row, bg=CARD, fg=GOLD, text=f"[{slot}]", font=(FONT, 9, "bold"))
                badge.pack(side="left", padx=(9, 5), pady=3)
                area = tk.Label(row, bg=CARD, fg=MUTED, font=(FONT, 9))
                area.pack(side="right", padx=(8, 10))
                stat = tk.Label(row, bg=CARD, font=(FONT, 9))
                stat.pack(side="right")
                label = tk.Label(row, bg=CARD, fg=TEXT, anchor="w", font=(FONT, 10, "bold"))
                label.pack(side="left", fill="x", expand=True)
                for widget in (row, badge, label, stat, area):
                    widget.bind("<Button-1>", lambda event: self.select_page(1))
                self.blocks[slot] = (label, stat, area)
            self.update_minimum_size()
        for target in targets:
            name, stat, area = self.blocks[target["slot"]]
            summary, _, color = target_lines(target, connected)
            name.configure(text=target["label"])
            stat.configure(text=summary, fg=color)
            location = "泡泡内" if target["inside"] else "泡泡外"
            if not connected or not target["current"]:
                location = "上次记录"
            area.configure(text=f"{location}  ·  {target['distance']} 格")
        self.content = None

    def update_minimum_size(self):
        # Preserve room for the status, diagnosis controls and at least a few log lines.
        minimum = 398 + 34 * len(self.blocks) + (46 if self.alert.winfo_manager() else 0)
        minimum += (self.tab_rows - 1) * self.buttons[0].winfo_reqheight()
        self.root.minsize(380, minimum)

    def toggle_pause(self):
        self.toggle.configure(state="disabled")
        self.poll("resume" if self.paused else "pause")

    def show_error(self, reply):
        error_id = reply.get("debug_id")
        if not error_id:
            if self.alert.winfo_manager():
                self.alert.pack_forget()
                self.update_minimum_size()
            return
        self.error_label.configure(text=f"游戏报错 #{error_id}")
        for button, mode in self.error_buttons:
            command = ("debug", dict(session=reply["session"], debug_id=error_id, mode=mode))
            button.configure(state="disabled" if reply["paused"] else "normal",
                             command=lambda cmd=command: self.handle_error(cmd))
        if not self.alert.winfo_manager():
            self.alert.pack(fill="x", padx=16, pady=(6, 0), before=self.tabs)
            self.update_minimum_size()

    def handle_error(self, command):
        for button, _ in self.error_buttons:
            button.configure(state="disabled")
        self.poll(command)

    def poll(self, control=None):
        if self.busy:
            if control:
                self.root.after(60, self.poll, control)
            return
        if self.timer is not None:
            self.root.after_cancel(self.timer)
            self.timer = None
        self.busy = True
        session, cursor = self.session, self.cursor

        def fetch():
            try:
                if isinstance(control, tuple):
                    action, fields = control
                    request(self.port, action, timeout=2, **fields)
                elif control:
                    request(self.port, control, timeout=2)
                reply = request(self.port, "events", timeout=2, since=cursor, session=session)
                if reply.get("status") != "ok" or not isinstance(reply.get("events"), list):
                    raise ValueError()
            except (OSError, ValueError, AttributeError):
                reply = None
            if reply is not None:
                # File processing stays on this worker. A failed archive should never
                # hide an active game prompt or block the diagnostic buttons.
                try:
                    reply["pages"] = self.recorder.update(reply)
                    reply["timings"] = self.recorder.timing_chart()
                    report = reply["pages"].get("测试报告", "")
                    if report.startswith(("无法读写", "警告")):
                        reply["archive_error"] = report.splitlines()[0]
                except Exception as exc:
                    reply["archive_error"] = f"记录处理失败 · {type(exc).__name__}  {exc}"
            self.responses.put(reply)

        threading.Thread(target=fetch, daemon=True).start()

    def drain(self):
        try:
            reply = self.responses.get_nowait()
        except queue.Empty:
            pass
        else:
            self.busy = False
            if reply is None:
                self.alert.pack_forget()
                self.status.configure(text="等待游戏响应", fg=GOLD)
                self.render_targets(self.targets, False)
                self.toggle.configure(state="disabled")
                self.render_page()
            else:
                self.apply(reply)
            self.timer = self.root.after(280 if reply else 950, self.poll)
        self.root.after(50, self.drain)

    def apply(self, reply):
        reset = self.session != reply["session"]
        if reset:
            self.follow = self.page_name in ("操作日志", *TOP_PAGES)
            self.scroll_positions.clear()
            self.rows.clear()
            self.pages = {}
            self.session = reply["session"]
            self.cursor = 0
        self.pages = reply.get("pages", self.pages)
        self.pages["后台负载"] = self.pages.get("性能监测", "")
        self.timings = reply.get("timings", ())
        self.pages["地区信息"] = region_text(reply.get("region"))
        self.pages["尸群统计"] = horde_text(reply.get("horde"))
        if reset or reply.get("playing"):
            self.survey = reply.get("ecology")
        self.pages["生态统计"] = cdda_ecology.summary(self.survey)
        self.archive_error = reply.get("archive_error", "")
        self.paused = reply["paused"]
        self.toggle.configure(text="恢复指令" if self.paused else "暂停指令", state="normal")
        phase = "角色行动" if reply["playing"] else "菜单或对话"
        self.show_error(reply)
        if reply.get("debug_id"):
            phase = "等待处理报错"
        elif reply.get("safe_mode") == "stop":
            phase = "安全模式暂停"
        elif self.archive_error:
            phase = "记录处理失败"
        self.game_time.configure(text=clock(reply["turn"]) if "turn" in reply else "")
        self.status.configure(text="●  " + ("指令已暂停" if self.paused else "已连接 · " + phase),
                              fg=GOLD if self.paused or reply.get("debug_id") or self.archive_error else MINT)
        plan = reply["plan"] or "等待新计划"
        self.plan.configure(text=plan if len(plan) <= 64 else plan[:63] + "…")
        self.render_targets(reply.get("targets", []))
        for event in reply["events"]:
            if event["seq"] <= self.cursor:
                continue
            self.cursor = event["seq"]
            if event["kind"] == "result":
                for row in reversed(self.rows):
                    if row["kind"] == "command" and row["number"] == event["number"]:
                        row["status"] = event["status"]
                        for key in ("game_seconds", "elapsed_ms"):
                            if key in event:
                                row[key] = event[key]
                        break
            elif (event["kind"] == "message" and event["number"] > 1 and self.rows
                  and self.rows[-1]["kind"] == "message" and self.rows[-1]["text"] == event["text"]):
                self.rows[-1] = dict(event)
            else:
                self.rows.append(dict(event))
        self.rows = self.rows[-256:]
        self.render_page()

    def resize_log(self, event):
        if self.chart is not None:
            self.chart.configure(width=max(230, event.width - 12))
        self.root.after_idle(self.follow_tail)

    def render_page(self, top=None):
        log = self.log
        body = self.pages.get(self.page_name) or EMPTY[self.page]
        key = (self.session, self.page, self.plan.cget("text"), self.archive_error,
               self.status.cget("text"), self.game_time.cget("text"),
               self.error_label.cget("text") if self.alert.winfo_manager() else "",
               self.cursor if self.page == 0 else body,
               self.survey if self.page_name == "生态统计" else None,
               self.timings if self.page_name == "性能监控" else None)
        if self.content == key:
            return
        self.content = key
        if top is None:
            top = log.yview()[0]
        log.configure(state="normal")
        if self.chart is not None:
            self.chart.destroy()
            self.chart = None
        log.delete("1.0", "end")
        if self.archive_error and not body.startswith(self.archive_error):
            log.insert("end", self.archive_error + "\n", "error")
        if self.page == 0 and self.rows:
            self.render_commands()
        else:
            if self.page == 1 and self.targets:
                log.insert("end", "最新状态\n", "heading")
                for target in self.targets:
                    summary, detail, color = target_lines(target, self.connected)
                    log.insert("end", f"[{target['slot']}]  {target['label']}    ", "normal")
                    log.insert("end", summary + "\n", "plan" if color == MINT else "note")
                    log.insert("end", detail + "\n", "number")
            for i, line in enumerate(body.splitlines()):
                tag = "normal"
                if line.startswith(("无法读写", "警告", "✗")):
                    tag = "error"
                elif self.page_name == "尸群统计":
                    if (len(line.split()) == 5 and line.startswith((" 1 ", " 2 ", " 3 ", " 4 "))
                            and all(value.isdigit() for value in line.split())):
                        row, *cells = line.split()
                        log.insert("end", f" {row} ", "axis")
                        for value in cells:
                            level = sum(int(value) >= limit for limit in (1, 3, 6, 12))
                            log.insert("end", f"{value:^6}", f"density{level}")
                            log.insert("end", " ", "axis")
                        log.insert("end", "\n", "axis")
                        continue
                    if line.startswith("      A      B"):
                        tag = "axis"
                    elif i == 0 or line.startswith(("区域密度图", "模拟迁入", "基线核对", "离场行动", "区域累计", "游荡尸群", "独立个体")):
                        tag = "heading"
                    elif line.startswith(("待查", "生成预算", "未加载")):
                        tag = "note"
                    elif line.startswith(("实体合计", "已核对")):
                        tag = "plan"
                    elif line.startswith(("范围", "  ", "使用 ")):
                        tag = "number"
                elif self.page_name == "性能监控":
                    if i == 0 and "慢样本" in line:
                        tag = "error"
                    elif i == 0 or line.startswith(("本次耗时分布", "其中世界模拟", "本次工作量", "场景统计", "全程峰值",
                                                    "视野与绘制", "车辆与缓存", "最近慢样本", "上次测试")):
                        tag = "heading"
                    elif line.startswith(("慢样本", "模拟最高", "总计最高", "[", "最大分项", "拆分后最大分项")):
                        tag = "note"
                    elif line.startswith(("模拟  ", "检查 ", "本地视野 ", "光照  ", "地图记忆  ")):
                        tag = "plan"
                    elif line.startswith(("总计  ", "模拟 ≥", "编译版本", "地图缓存内", "绘制刷新内", "视野明细")):
                        tag = "number"
                elif i == 0 or line.startswith(("种群明细", "生境与资源", "区域生态", "实体收支")):
                    tag = "heading"
                elif line.startswith("✓"):
                    tag = "plan"
                elif line.startswith(("?", "…")):
                    tag = "note"
                elif line == "归档位置":
                    tag = "number"
                log.insert("end", line + "\n", tag)
                if i == 1 and self.page_name == "生态统计" and self.survey:
                    self.chart = tk.Canvas(log, bg=CARD, highlightthickness=0, height=174,
                                           width=max(230, log.winfo_width() - 12))
                    self.chart.bind("<Configure>", lambda e: cdda_ecology.draw(e.widget, self.survey))
                    log.window_create("end", window=self.chart)
                    log.insert("end", "\n")
                if (self.page_name == "性能监控" and self.timings and self.chart is None
                        and line.startswith("总计  ")):
                    self.chart = tk.Canvas(log, bg=CARD, highlightthickness=0, height=112,
                                           width=max(230, log.winfo_width() - 12))
                    self.chart.bind("<Configure>", lambda e: draw_timings(e.widget, self.timings))
                    self.chart.bind("<MouseWheel>", lambda e: log.event_generate("<MouseWheel>", delta=e.delta))
                    log.window_create("end", window=self.chart)
                    log.insert("end", "\n")
        log.configure(state="disabled")
        from cdda_session import publish_log
        publish_log(self.port, self)
        if self.follow:
            self.follow_tail()
            log.after_idle(self.follow_tail)
        else:
            log.yview_moveto(top)

    def render_commands(self):
        log = self.log
        for row in self.rows:
            kind, text, status = row["kind"], row["text"], row["status"]
            if "turn" in row:
                log.insert("end", clock(row["turn"]) + "  ", "stamp")
            if kind == "command":
                log.insert("end", f"指令 {row['number']:02d}    ", "number")
                log.insert("end", describe(text) + "    ", "normal")
                tag = "muted" if status in ("read", "sent", "dispatched") else (
                    "plan" if status in ("moved", "waited") else "warn")
                log.insert("end", STATUS.get(status, "等待回执") + "\n", tag)
                times = []
                if "wall_ms" in row:
                    wall = datetime.fromtimestamp(row["wall_ms"] / 1000)
                    times.append("本机 " + wall.strftime("%H:%M:%S"))
                if "game_seconds" in row:
                    times.append(f"游戏 {row['game_seconds']:+} 秒")
                if "elapsed_ms" in row:
                    ms = row["elapsed_ms"]
                    times.append(f"用时 {ms:.1f} 毫秒" if ms < 1000 else f"用时 {ms/1000:.2f} 秒")
                if times:
                    log.insert("end", "    " + "  ·  ".join(times) + "\n", "number")
            elif kind == "message":
                warning = status == "warning"
                log.insert("end", "游戏警告    " if warning else "游戏消息    ",
                           "warn" if warning else "number")
                count = row["number"]
                log.insert("end", text + (f"  ×{count}" if count > 1 else "") + "\n",
                           "warn" if warning else "normal")
            elif kind == "safety":
                log.insert("end", "安全提示    " + text + "\n", "plan" if status == "cleared" else "warn")
            elif kind == "error":
                suffix = "  ·  已按同一处忽略" if status == "ignored" else ""
                log.insert("end", f"游戏报错 #{row['seq']}{suffix}\n", "error")
                summary = error_summary(text)
                if summary:
                    log.insert("end", summary + "\n", "normal")
                log.insert("end", text + "\n", "muted" if summary else "normal")
            elif kind == "error_result":
                result = "已继续，本次运行忽略同一处报错" if status == "ignored" else "已仅跳过这一次"
                log.insert("end", f"报错 #{row['number']}    {result}\n", "note")
            elif kind == "control":
                log.insert("end", CONTROL.get(text, "状态更新") + "\n", "note")
            elif kind in ("watch", "unwatch"):
                log.insert("end", "标记    " if kind == "watch" else "取消标记    ", "plan")
                log.insert("end", text + "\n", "normal")
            elif kind in ("plan", "note"):
                log.insert("end", "计划    " if kind == "plan" else "说明    ", kind)
                log.insert("end", text + "\n", "normal")
            elif kind in ("start", "end"):
                log.insert("end", "开始测试    " if kind == "start" else "结束测试    ", "heading")
                log.insert("end", text + "\n", "normal")
            else:
                log.insert("end", text + "\n", "normal")


def run(port=18888):
    from cdda_session import register_log
    root = tk.Tk()
    release = register_log(root, port)
    if not release:
        root.destroy()
        return
    root.command_log = LogWindow(root, port)
    if root.tk.call("tk", "windowingsystem") == "win32":
        import ctypes
        root.update_idletasks()
        user = ctypes.windll.user32
        hwnd = user.GetParent(root.winfo_id())
        user.SetPropW(hwnd, "CDDA.TestPort", port)
    try:
        root.mainloop()
    finally:
        release()


if __name__ == "__main__":
    run()
