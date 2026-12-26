"""Read-only WWMI shader inventory. Invoke with the WWMI and Win64 folders, redirect UTF-8 stdout to Markdown."""
import argparse
import collections
import fnmatch
import re
import sys
from pathlib import Path

BASE = Path(__file__).resolve().parents[1]


def read(path):
    raw = path.read_bytes()
    return raw.decode("utf-16" if raw.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig", "replace")


def sections(path):
    rows = []
    for i, raw in enumerate(read(path).splitlines(), 1):
        s = raw.strip()
        if not s or s.startswith(";"):
            continue
        if s.startswith("[") and "]" in s:
            rows.append((s[1:s.index("]")].strip(), i, []))
        elif rows:
            rows[-1][2].append(s)
        elif re.match(r"condition\s*=", s, re.I):
            raise ValueError(f"{path}:{i} conditional include requires engine verification")
    return rows


def values(lines, key):
    return [s.partition("=")[2].strip() for s in lines if s.partition("=")[0].strip().lower() == key]


def load(root):
    main = root / "d3dx.ini"
    files = {main: sections(main)}
    opts = next(b for n, _, b in files[main] if n.lower() == "include")
    excludes = values(opts, "exclude_recursive")

    def walk(folder):
        for f in sorted(folder.iterdir(), key=lambda p: (p.is_dir(), p.name.lower())):
            if any(fnmatch.fnmatchcase(f.name.lower(), mask.lower()) for mask in excludes):
                continue
            if f.is_dir():
                yield from walk(f)
            elif f.suffix.lower() == ".ini":
                yield f

    queue = [main]
    for source in queue:
        for name, _, lines in files[source]:
            if not name.lower().startswith("include"):
                continue
            for line in lines:
                key, _, val = line.partition("=")
                key = key.strip().lower()
                if key not in ("include", "include_recursive"):
                    continue
                path = source.parent / val.strip()
                for f in walk(path) if key == "include_recursive" else [path]:
                    if f not in files:
                        files[f] = sections(f)
                        queue.append(f)
    user = root / next(iter(values(opts, "user_config")), "d3dx_user.ini")
    if user.exists():
        files[user] = sections(user)
    return files, excludes


def pairs(win64):
    folder = win64 / "wwmi_dx12" / "pairs"
    sources = [p for p in sorted(folder.glob("*.shaderpairs"), key=lambda p: (p.name.lower(), p.name)) if not p.name.lower().startswith("disabled_")]
    selected = {}
    for f in sources + [BASE / "shaderpairs" / "wwmi_dx12_seed.shaderpairs"]:
        for line in read(f).splitlines():
            fields = re.split("[#;]", line)[0].lower().split()
            if len(fields) >= 2 and all(re.fullmatch("[0-9a-f]{16}", x) and int(x, 16) for x in fields[:2]):
                if len(fields) > 2 and not re.fullmatch("[0-9a-f]{8}", fields[2]):
                    continue
                selected.setdefault(fields[0], fields[1])
    result = collections.defaultdict(list)
    for dx12, dx11 in selected.items():
        result[dx11].append(dx12)
    return result, sources


def purpose(name, lines):
    if "run = CommandListUIShader" in lines:
        return "隐藏界面，$swapvar == 1"
    if "run = CommandListWorldShader" in lines:
        return "世界雾效，$world == 1"
    if "Resonators" in name:
        return "共鸣者预览缩放判据"
    if "UIDOFF" in name:
        return "UID 自定义 PS，$UID 和 enable_mods"
    return " · ".join(s for s in lines if not s.lower().startswith(("hash", "allow_duplicate_hash", "endif")))


def report(root, win64):
    files, excludes = load(root)
    aliases, external = pairs(win64)
    config = win64 / "wwmi_dx12.ini"
    settings = next(b for n, _, b in sections(config) if n.lower() == "wwmi-dx12")
    overrides, regex = [], []
    for f, groups in files.items():
        rel = f.relative_to(root)
        for name, line, body in groups:
            if name.lower().startswith("shaderoverride"):
                h = next(iter(values(body, "hash")), "").lower()
                overrides.append((rel, line, name, h, purpose(name, body)))
            elif name.lower().startswith("shaderregex") and "." not in name:
                parts = [(n, i, b) for n, i, b in groups if n.lower().startswith(name.lower() + ".")]
                regex.append((rel, line, name, body, parts))
    print("# WWMI 着色器覆盖清单\n")
    print(f"依据 `{root / 'd3dx.ini'}` 的包含链及排除项 `{', '.join(excludes)}`。")
    print(f"读取 `{config}`，外置配对文件 {len(external)} 份，内置表取自本次源码。")
    print("无配对表示表中找不到 DX11 对应项。原生哈希、专用适配及实际帧命中需要分开验证。\n")
    defaults = {"shader_regex": "未指定，局部遮罩按需处理", "hide_uid": "未指定，可跟随 HideUI 完整预设", "hide_char_outlines": "0（默认）"}
    print(" | ".join(f"`{k}={next(iter(values(settings, k)), default)}`" for k, default in defaults.items()))
    print("\n| 范围 | INI | 含覆盖的文件 | Override 节 | 不同哈希 | 有配对的哈希 | Regex 主组 |\n|---|---:|---:|---:|---:|---:|---:|")
    for prefix in ("Mods", "Core", ""):
        def selected(p):
            return not prefix or p.parts[0].lower() == prefix.lower()
        rows = [r for r in overrides if selected(r[0])]
        hashes = {r[3] for r in rows if r[3]}
        print(f"| {prefix or '全加载链'} | {sum(selected(f.relative_to(root)) for f in files)} | {len({r[0] for r in rows})} | {len(rows)} | {len(hashes)} | {len(hashes & aliases.keys())} | {sum(selected(r[0]) for r in regex)} |")
    print("\n## ShaderRegex\n")
    print("无 Pattern 的命令挂接需检查绘制回调。通用 DXIL 改写受 shader_regex 控制。单独的局部遮罩和 RabbitFX 另有专用路径。\n")
    for f, line, name, body, parts in regex:
        print(f"### {name}\n\n`{f}:{line}`\n")
        print(" · ".join(f"`{s}`" for s in body))
        for section, i, commands in parts:
            print(f"\n- {section[len(name)+1:]}，第 {i} 行", end="")
            if section.lower().endswith("insertdeclarations"):
                print("，" + "、".join(re.findall(r"\bt\d+\b", " ".join(commands))), end="")
        print("\n")
    print("## ShaderOverride\n")
    for f, rows in group_files(overrides).items():
        print(f"### {f}\n\n| 行 | 节名 | DX11 目标 | 配对的 DX12 哈希 | 用途或执行条件 |\n|---:|---|---|---|---|")
        for _, line, n, h, usage in rows:
            known = "、".join(aliases.get(h, [])) or "未确认"
            usage = usage.replace("|", "&#124;")
            print(f"| {line} | {n} | {h} | {known} | {usage} |")
        print()


def group_files(rows):
    result = collections.defaultdict(list)
    for row in rows:
        result[row[0]].append(row)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("wwmi", type=Path)
    parser.add_argument("win64", type=Path)
    args = parser.parse_args()
    sys.stdout.reconfigure(encoding="utf-8")
    report(args.wwmi.resolve(), args.win64.resolve())
