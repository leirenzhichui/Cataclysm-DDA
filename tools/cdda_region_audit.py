"""Export the running world's terrain rules without loading or generating maps."""
import argparse
from collections import Counter
import csv
from pathlib import Path

from cdda_automation import request

REASONS = {"unknown": "没有匹配规则", "conflict": "配置冲突", "override": "模组覆盖待核实",
           "readonly": "仅分类或使用独立规则", "special": "特殊地点或非预期继承", "sensitive": "危险或剧情保护"}


def audit(port, path):
    rows = []
    total = None
    while total is None or len(rows) < total:
        page = request(port, "region-catalog", offset=len(rows))
        if total is None:
            total = page["total"]
        if not page.get("regions") or page["total"] != total:
            raise RuntimeError("目录不完整或载入数据已变化")
        rows.extend(page["regions"])
    if len(rows) != total or len({r["terrain"] for r in rows}) != total:
        raise RuntimeError("目录数量不符或存在重复地形")
    result = Counter()
    with path.open("w", encoding="utf-8-sig", newline="") as output:
        writer = csv.writer(output)
        writer.writerow(["地形", "来源", "首访规则", "原因或后续条件", "匹配方式", "配置", "父类型"])
        for r in rows:
            guard = r["guard"]
            if not guard:
                mode = "外围候选" if r["base"] == "facility" else "建筑候选"
                reason = "需核实地表、特殊地点、额外事件、现场通路、生成基线和保护条件"
            else:
                mode = "未适配" if guard in ("unknown", "conflict", "override") else "只读"
                reason = REASONS.get(guard, guard)
            result[mode] += 1
            writer.writerow([r["terrain"], r["source"], mode, reason, r["method"], r["profile"], r["parent"]])
    return result


if __name__ == "__main__":
    args = argparse.ArgumentParser(description="导出建筑与设施首访规则清单，荒野与异常另行判定")
    args.add_argument("--port", type=int, default=18888)
    args.add_argument("output", type=Path)
    options = args.parse_args()
    print(dict(audit(options.port, options.output)))
