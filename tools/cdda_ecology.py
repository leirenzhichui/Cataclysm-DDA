"""Read-only view of a fixed CDDA ecology survey."""

MEAL_SOURCES = ("predator_local", "predator_range", "predator_kill", "predator_carrion")
JUVENILE_FIELDS = ("juvenile_initial", "juvenile_born", "juvenile_matured", "juvenile_dead",
                   "juvenile_starved", "juvenile_in", "juvenile_out", "pup_meals")
TRANSFER_FIELDS = ("abstracted", "realized", "juvenile_abstracted", "juvenile_realized")


def elapsed(seconds, year):
    days = seconds / 86400
    if days >= year:
        return f"{days/year:.2f} 年"
    return f"{days:.1f} 天" if days >= 1 else f"{seconds/3600:.1f} 小时"


def snapshot_time(turn):
    if turn < 0:
        return "暂无"
    days, seconds = divmod(turn, 86400)
    return f"游戏第 {days + 1} 天 {seconds//3600:02}:{seconds//60%60:02}:{seconds%60:02}"


def regional_snapshot(data):
    """Regional indices describe the last settlement, independently of the live census."""
    region = data.get("region")
    if not region:
        return ""
    title = "区域生态  ·  离场后按月估算"
    if not region["cells"]:
        return title + "  ·  暂无地块记录"
    return "\n".join([
        f"{title}  ·  最近结算 {snapshot_time(region['through'])}",
        f"记录 {region['cells']} 块   仍在按月模拟 {region['active']} 块   各地块累计推进 {region['months']} 个月",
        "地块平均指数（0–100）",
        f"鹿群 {region['deer']}   狼群 {region['wolves']}   野兔 {region['rabbits']}   松鼠 {region['squirrels']}",
        f"植被 {region['vegetation']}   小猎物 {region['prey']}   食物压力 {region['pressure']}   危险 {region['threat']}",
    ])


def transfers(rows):
    if not rows or not all(k in r for r in rows for k in TRANSFER_FIELDS):
        return ""
    removed, created, young_removed, young_created = (sum(r[k] for r in rows) for k in TRANSFER_FIELDS)
    return (f"转入区域 {removed} 只（幼体 {young_removed}）   "
            f"恢复实体 {created} 只（幼体 {young_created}）")


def generations(rows):
    """Summarize a single observation. Older journals did not measure lineage."""
    if not rows or not all({"old_age", "descendants", "max_generation"} <= r.keys() for r in rows):
        return ""
    deaths = sum(r["old_age"] for r in rows)
    descendants = sum(r["descendants"] for r in rows)
    highest = max(r["max_generation"] for r in rows)
    return f"自然死亡 {deaths} 只   现存后代 {descendants} 只   最高世代 {highest}"


def predator_meals(rows):
    """Meal counts belong to the predator at the time of feeding."""
    if not rows or not all(k in r for r in rows for k in MEAL_SOURCES):
        return ""
    local, nearby, kills, carrion = (sum(r[k] for r in rows) for k in MEAL_SOURCES)
    return (f"捕食者累计 {local + nearby + kills + carrion} 餐   "
            f"本地小猎物 {local}   邻地小猎物 {nearby}   实体捕猎 {kills}   腐肉 {carrion}")


def juveniles(rows):
    """Use the latest cumulative counts. A pup's meal is already a predator meal."""
    if not rows or not all(k in r for r in rows for k in JUVENILE_FIELDS):
        return ""
    initial, born, matured, dead, starved, entered, left, meals = (
        sum(r[k] for r in rows) for k in JUVENILE_FIELDS)
    line = (f"幼体期初 {initial}   出生 {born}   长成 {matured}   死亡 {dead}（其中饿死 {starved}）"
            f"   迁入 {entered}   迁出 {left}")
    if any(r.get("id") == "mon_wolf" for r in rows):
        line += f"   幼狼小猎物 {meals} 餐"
    return line


def summary(data):
    if not data:
        return ""
    rows = sorted(data["species"], key=lambda r: (-r["alive"], r["name"]))
    total = lambda key: sum(r[key] for r in rows)
    age = elapsed(data["sampled"] - data["start"], data["year_days"])
    label = "泡泡内实点" if data["local"] else "离场，上次实点"
    lines = [f"生态样区  ·  {age}  ·  {data['season']}  ·  {label} {total('alive')} 只",
             f"中心 {tuple(data['center'])}  ·  108×108 格  ·  {snapshot_time(data['sampled'])}"]
    region = regional_snapshot(data)
    if region:
        lines.extend([region, "实体收支  ·  图表仅含泡泡内实点"])
    changes = transfers(rows)
    if changes:
        lines.extend([changes, "转入和恢复不计入出生、死亡、迁徙或随机补充。"])
    lines.append(f"期初 {total('initial')}   出生 {total('born')}   死亡 {total('dead')}   "
                 f"迁入 {total('in')}   迁出 {total('out')}   随机补充 {total('added')}")
    lines.append(f"自然扩散 {total('spread')} 次   区域调入 {total('arrival')} 次   "
                 f"饿死 {total('starved')} 只   被捕食 {total('hunted')} 只")
    lineage = generations(rows)
    if lineage:
        lines.append(lineage)
    meals = predator_meals(rows)
    if meals:
        lines.append(meals)
    young = juveniles(rows)
    if young:
        lines.append(young)
    lines.append("种群明细  ·  幼体归入成年物种")
    for r in rows:
        expected = (r["initial"] + r["born"] - r["dead"] + r["in"] - r["out"] + r["added"]
                    - r.get("abstracted", 0) + r.get("realized", 0))
        delta = r["alive"] - expected
        reserve = f"储能 {r['reserve']}%" if r["alive"] else "暂无个体"
        lines.append(f"{r['name']}  {r['initial']} → {r['alive']} 只   幼体 {r['young']}   "
                     f"低饱腹 {r['hungry']}   {reserve}")
        lines.append(f"    生 {r['born']}   死 {r['dead']}   入 {r['in']}   出 {r['out']}   补 {r['added']}")
        if changes and any(r[k] for k in TRANSFER_FIELDS):
            lines.append("    " + transfers([r]))
        if lineage:
            lines.append("    " + generations([r]))
        if meals and any(r[k] for k in MEAL_SOURCES):
            lines.append("    " + predator_meals([r]))
        if young and (r["young"] or r["id"] == "mon_wolf" or any(r[k] for k in JUVENILE_FIELDS)
                      or r.get("juvenile_abstracted") or r.get("juvenile_realized")):
            lines.append("    " + juveniles([r]))
            expected = (r["juvenile_initial"] + r["juvenile_born"] + r["juvenile_in"]
                        - r["juvenile_out"] - r["juvenile_dead"] - r["juvenile_matured"]
                        - r.get("juvenile_abstracted", 0) + r.get("juvenile_realized", 0))
            if data["local"] and r["young"] != expected:
                lines.append(f"警告  {r['name']}幼体实点与事件推算相差 {r['young'] - expected:+d} 只，需核对。")
        if r["hunted"]:
            lines.append(f"    被捕食 {r['hunted']} 只")
        if data["local"] and delta:
            lines.append(f"警告  {r['name']} 实点与事件推算相差 {delta:+d} 只，需核对。")
    if not rows:
        lines.append("本次调查尚未记录到参与需求模拟的动物。")
    if lineage:
        lines.append("自然死亡已计入死亡总数。后代含已长成个体，世代从首代幼崽记为 1，仅统计现存个体。")
    if meals:
        lines.append("餐次按进食时处于样区内的捕食者统计。被捕食数量按猎物统计。")
    if young:
        lines.append("幼体长成后仍计入种群。幼狼小猎物餐次已计入本地和邻地小猎物。")
    lines.extend(["生境与资源  ·  仅统计已登记库存",
                  f"草料 {data['stock']}/{data['capacity']} 份（{data['stores']} 区）   "
                  f"越冬 {data['winter']} 份   小型猎物 {data['prey']} 份",
                  f"草地 {data['grass']} 格   已啃短 {data['grazed']} 格   "
                  f"恢复中 {data['growing']} 格   已恢复 {data['restored']} 次",
                  f"火场 {data['fires']} 格   普通丧尸 {data['zombies']} 只",
                  f"实点 {len(data['history'])} 个时间点   本次采样 {data['micros']/1000:.2f} 毫秒",
                  "迁入迁出只计跨样区边界。扩散和区域调入按目的地另记。",
                  "低饱腹指低于 25%。小型猎物为食物储备，不计入动物总数。"])
    return "\n".join(lines)


def draw(canvas, data):
    canvas.delete("all")
    chart = data["history"]
    if not chart:
        return
    palette = ("#79d7b8", "#eac78a", "#8fbfff", "#ff9985", "#d0afff")
    series = sorted(data["species"], key=lambda r: -max(
        point.get(r["id"], 0) for _, point in chart))[:len(palette)]
    w = max(230, canvas.winfo_width())
    font = ("Microsoft YaHei UI", 9)
    left, right, top, bottom = 34, w - 18, 17, 121
    high = max(2, max((max(p.values(), default=0) for _, p in chart), default=0))
    high += high % 2
    for i in range(3):
        y = top + (bottom - top) * i / 2
        canvas.create_line(left, y, right, y, fill="#36484f")
        canvas.create_text(left - 6, y, text=str(high * (2-i)//2), font=font, anchor="e", fill="#a1b1b5")
    end = chart[-1][0]
    canvas.create_text(left, bottom + 13, text="起点", anchor="w", font=font, fill="#a1b1b5")
    label = elapsed(end, data["year_days"]) if end else "等待下次实点"
    canvas.create_text(right, bottom + 13, text=label, anchor="e", font=font, fill="#a1b1b5")
    x, y = 12, 159
    for row, color in zip(series, palette):
        points = [(left + t / max(1, end) * (right - left),
                   bottom - p.get(row["id"], 0) / high * (bottom - top)) for t, p in chart]
        if len(points) > 1:
            canvas.create_line(*points, width=2, fill=color)
        for px, py in points:
            canvas.create_oval(px-2, py-2, px+2, py+2, fill=color, outline="")
        item = canvas.create_text(x, y, anchor="w", text="● " + row["name"], font=font, fill=color)
        if canvas.bbox(item)[2] > w - 8 and x > 12:
            x, y = 12, y + 21
            canvas.coords(item, x, y)
        x = canvas.bbox(item)[2] + 15
    canvas.configure(height=y+15)
