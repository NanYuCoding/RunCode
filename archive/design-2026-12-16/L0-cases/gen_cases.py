import os
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "design" / "L0-语法语义示例.md"
OUT = ROOT / "design" / "L0-cases"
FROZEN_FILE = OUT / "frozen.txt"
FROZEN = set()
if FROZEN_FILE.exists():
    FROZEN = {ln.strip() for ln in FROZEN_FILE.read_text(encoding="utf-8").splitlines() if ln.strip() and not ln.startswith("#")}
NFROZEN_FILE = OUT / "negative-checked.txt"
NFROZEN = set()
if NFROZEN_FILE.exists():
    NFROZEN = {ln.strip() for ln in NFROZEN_FILE.read_text(encoding="utf-8").splitlines() if ln.strip() and not ln.startswith("#")}
DEFPOS_FILE = OUT / "deferred-positive.txt"
DEFPOS = set()
if DEFPOS_FILE.exists():
    DEFPOS = {ln.strip() for ln in DEFPOS_FILE.read_text(encoding="utf-8").splitlines() if ln.strip() and not ln.startswith("#")}
DEFNEG_FILE = OUT / "deferred-negative.txt"
DEFNEG = set()
if DEFNEG_FILE.exists():
    DEFNEG = {ln.strip() for ln in DEFNEG_FILE.read_text(encoding="utf-8").splitlines() if ln.strip() and not ln.startswith("#")}
POS = OUT / "positive"
CHECKED = POS / "checked"
UNCHECKED = POS / "unchecked"
DEFPOS_DIR = POS / "deferred"
NEG = OUT / "negative"
NEG_CHECKED = NEG / "checked"
NEG_UNCHECKED = NEG / "unchecked"
DEFNEG_DIR = NEG / "deferred"

def slug_for(heading: str) -> str:
    m = re.match(r"L0-(\S+)\s+", heading)
    if m:
        return "L0-" + re.sub(r"[^A-Za-z0-9]+", "-", m.group(1)).strip("-")
    s = re.sub(r"[^A-Za-z0-9]+", "-", heading).strip("-")
    return s or "case"

def extract_blocks(section: str, marker: str):
    pos = section.find(marker)
    if pos < 0:
        return []
    tail = section[pos + len(marker):]
    # stop at the other side's line-start marker, not an inline ❌ in a comment
    stops = [m.start() for m in re.finditer(r"(?m)^(✅|❌)", tail)]
    if stops:
        tail = tail[:min(stops)]
    blocks = []
    for m in re.finditer(r"```(rc|text|json)?\s*\n(.*?)```", tail, re.S):
        blocks.append((m.group(2).strip("\n"), (m.group(1) or "text")))
    return blocks

def intro_for(body: str, heading: str) -> str:
    before = body.split("✅")[0].strip()
    if not before:
        return heading
    lines = [ln.strip() for ln in before.splitlines() if ln.strip()]
    text = " ".join(lines)
    if text.startswith("规则："):
        text = text[len("规则："):].strip()
    return text or heading

def comment_lines(prefix: str, text: str) -> str:
    return "\n".join("// " + prefix + ln for ln in text.splitlines())

def make_header(heading: str, side: str, rule: str) -> str:
    if side == "positive":
        expect = "预期合法；本文件展示正面写法。"
    else:
        expect = "预期非法；本文件包含故意错误写法，不要当作可编译代码。"
    return (
        f"// L0 case: {heading}\n"
        f"// 检查点：{heading}\n"
        + comment_lines("规则：", rule)
        + "\n"
        f"// 本文件：{side}\n"
        f"// 期望：{expect}\n"
        f"// 逐行标注：✅ 合法 / ⚠ 合法但危险 / ❌ 预期错误\n"
        f"// 来源：design/L0-语法语义示例.md\n"
        f"// 备注：negative 文件用于检查错误诊断，不是可运行示例。\n\n"
    )

def annotate_rc(block: str, side: str) -> str:
    mark = "// ✅" if side == "positive" else "// ❌"
    out = []
    for line in block.splitlines():
        s = line.rstrip()
        if not s.strip():
            out.append("")
        elif "//" in s:
            out.append(s)
        else:
            out.append(s + "  " + mark)
    return "\n".join(out)

def rc_text(blocks, side: str) -> str:
    out = []
    for block, lang in blocks:
        if lang == "rc":
            out.append(annotate_rc(block, side))
        else:
            prefix = "// json: " if lang == "json" else "// "
            out.append("\n".join(prefix + line for line in block.splitlines()))
    return "\n\n".join(out) + "\n"

def main():
    text = SRC.read_text(encoding="utf-8")
    parts = re.split(r"^### (L0-[^\n]+)$", text, flags=re.M)
    # parts: [prefix, heading, body, heading, body, ...]
    os.makedirs(OUT, exist_ok=True)
    for d in (CHECKED, UNCHECKED, DEFPOS_DIR, NEG_CHECKED, NEG_UNCHECKED, DEFNEG_DIR):
        d.mkdir(parents=True, exist_ok=True)
    for d in (UNCHECKED, NEG_UNCHECKED):
        for p in d.glob("*.rc"):
            p.unlink()
    seen = {}
    rows = []
    for i in range(1, len(parts), 2):
        heading = parts[i].strip()
        body = parts[i + 1] if i + 1 < len(parts) else ""
        body = re.split(r"^## ", body, maxsplit=1, flags=re.M)[0]
        pos = extract_blocks(body, "✅")
        neg = extract_blocks(body, "❌")
        base = slug_for(heading)
        n = seen.get(base, 0) + 1
        seen[base] = n
        name = base + ("" if n == 1 else f"-{n}") + ".rc"
        frozen = name in FROZEN
        deferred = name in DEFPOS
        if deferred:
            display = f"positive/deferred/{name}"
        elif frozen:
            display = f"positive/checked/{name}"
        else:
            display = f"positive/unchecked/{name}"
        nfrozen = name in NFROZEN
        ndeferred = name in DEFNEG
        if ndeferred:
            ndisplay = f"negative/deferred/{name}"
        elif nfrozen:
            ndisplay = f"negative/checked/{name}"
        else:
            ndisplay = f"negative/unchecked/{name}"
        rule = intro_for(body, heading)
        if pos:
            if not frozen and not deferred:
                (UNCHECKED / name).write_text(
                    make_header(heading, "positive", rule)
                    + "// 正面示例：\n"
                    + rc_text(pos, "positive"),
                    encoding="utf-8",
                )
        else:
            if not deferred:
                (UNCHECKED / name).write_text(
                    make_header(heading, "positive", rule) + "// 无正面示例（后置接口）。\n",
                    encoding="utf-8",
                )
        if neg:
            if not nfrozen and not ndeferred:
                (NEG_UNCHECKED / name).write_text(
                    make_header(heading, "negative", rule)
                    + "// 反面示例（预期编译错误）：\n"
                    + rc_text(neg, "negative"),
                    encoding="utf-8",
                )
        else:
            if not ndeferred:
                (NEG_UNCHECKED / name).write_text(
                    make_header(heading, "negative", rule) + "// 无独立反面示例。\n",
                    encoding="utf-8",
                )
        rows.append((heading, display, ndisplay, bool(pos), bool(neg)))

    index = [
        "# L0 正反例 .rc 文件索引",
        "",
        "> 由 `design/L0-语法语义示例.md` 自动拆分（2026-11-23）。",
        f"> 共 {len(rows)} 组；positive 预期合法，negative 预期非法。",
        "> 每个文件头含：检查点、规则、期望、逐行标注说明。",
        f"> positive checked {len(FROZEN)} / negative checked {len(NFROZEN)}；清单见 `FROZEN.md` / `NEGATIVE.md`。",
        f"> positive deferred {len(DEFPOS)} / negative deferred {len(DEFNEG)}；清单见 `DEFERRED.md`。",
        "> 未检查的在各自 `unchecked/`；不要手工改，改源文档后重跑 `gen_cases.py`。",
        "",
        "| L0 项 | positive | negative |",
        "|---|---|---|",
    ]
    for heading, pname, nname, has_pos, has_neg in rows:
        index.append(f"| {heading} | `{pname}` | `{nname}` |")
    index += [
        "",
        f"共 {len(rows)} 组，{sum(1 for _,_,_,p,n in rows if p)} 个 positive，{sum(1 for _,_,_,p,n in rows if n)} 个 negative。",
    ]
    (OUT / "README.md").write_text("\n".join(index) + "\n", encoding="utf-8")
    print(f"generated {len(rows)} cases")

if __name__ == "__main__":
    main()
