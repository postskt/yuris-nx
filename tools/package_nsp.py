#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""package_nsp.py — yuris-nx 完整数据 NSP 打包（fill30）

把 tools/package.py 产出的 sdmc 数据包（config.json + pac/*.ypf）打包成可安装的
完整数据 .nsp：romfs 内嵌游戏数据，exefs 为 yuris-nx ELF 经 elf2nso 的 main，
control 为 16 语言槽 NACP + 256x256 JPEG 图标。

???
  1. 纯 ASCII 暂存目录（hacpack 不吃非 ASCII 路径）
  2. Program NCA（exefs + romfs）→ Control NCA → Meta NCA（传前两者）→ PFS0
  3. nstool -k <keys> --verify --listfs <nsp> 校验

铁律：源目录只读；不反汇编引擎 EXE；游戏资源只落 scratch/暂存区，不入库。

用法:
  python -I tools/package_nsp.py --package <pkgdir> --elf build-nx/../yuris-nx.elf \
      --keys <prod.keys> --out <out.nsp> --stage pack_tmp \
      --titleid <unique-title-id> --title "游戏名" --author "yuris-nx cleanroom" \
      --icon icon.png --font font.ttc --lazy Graphics,Sounds --verify [--keep-stage]
"""
import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path

SCHEMA = "ynx-nsp-1"


def die(msg):
    print(f"[nsp] ERROR: {msg}", file=sys.stderr)
    raise SystemExit(1)


def run(label, args, cwd=None, quiet=False):
    print(f"[nsp] {label}: {' '.join(str(a) for a in args)}", flush=True)
    r = subprocess.run([str(a) for a in args], cwd=cwd, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    out = (r.stdout or "") + (r.stderr or "")
    if not quiet:
        for line in out.strip().splitlines()[-8:]:
            print("       " + line)
    if r.returncode != 0:
        print(out[-4000:], file=sys.stderr)
        die(f"{label} failed (rc={r.returncode})")
    return out


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def find_tool(names, extra=None):
    cands = []
    if extra:
        cands.append(extra)
    dev = os.environ.get("DEVKITPRO")
    if dev:
        cands += [os.path.join(dev, "tools", "bin", n) for n in names]
        cands += [os.path.join(dev, "tools", "bin", n + ".exe") for n in names]
    for n in names:
        w = shutil.which(n)
        if w:
            cands.append(w)
    for c in cands:
        if c and os.path.isfile(c):
            return os.path.abspath(c)
    return None


def pfs0_write(dst, files):
    strtab = b""
    noff = []
    for f in files:
        noff.append(len(strtab))
        strtab += f.name.encode() + b"\0"
    offset = 0
    entries = []
    for f, no in zip(files, noff):
        size = f.stat().st_size
        entries.append((offset, size, no))
        offset += size
    with open(dst, "wb") as out:
        out.write(struct.pack("<4sIII", b"PFS0", len(files), len(strtab), 0))
        for off, size, no in entries:
            out.write(struct.pack("<QQII", off, size, no, 0))
        out.write(strtab)
        for f in files:
            with open(f, "rb") as src:
                shutil.copyfileobj(src, out, 1 << 22)


def build_nacp(nacptool, title, author, version, tid, out_path):
    """生成 16 语言槽 NACP：每槽 0x300 = 名称 0x200 + 发行商 0x100。"""
    run("nacptool", [nacptool, "--create", title, author, version, out_path,
                     "--titleid=" + tid], quiet=True)
    b = bytearray(open(out_path, "rb").read())
    if len(b) != 0x4000:
        die(f"NACP size {len(b)} != 0x4000")
    name = title.encode("utf-8")[:0x1FF] + b"\0"
    pub = author.encode("utf-8")[:0xFF] + b"\0"
    for i in range(16):
        base = i * 0x300
        b[base:base + 0x200] = b"\0" * 0x200
        b[base + 0x200:base + 0x300] = b"\0" * 0x100
        b[base:base + len(name)] = name
        b[base + 0x200:base + 0x200 + len(pub)] = pub
    # 四处一致中的 NACP 两处（nacptool 另写 0x30b0，一并覆盖）
    t = struct.pack("<Q", int(tid, 16))
    for off in (0x3038, 0x3078, 0x30B0):
        b[off:off + 8] = t
    open(out_path, "wb").write(b)
    return bytes(b)


def make_icon(src, out_dat):
    try:
        from PIL import Image, ImageDraw
    except Exception as e:  # pragma: no cover
        die(f"Pillow required for icon: {e}")
    if src and os.path.isfile(src):
        im = Image.open(src).convert("RGB")
        if im.size != (256, 256):
            im = im.resize((256, 256), Image.Resampling.LANCZOS)
    else:
        im = Image.new("RGB", (256, 256), (24, 32, 48))
        d = ImageDraw.Draw(im)
        for y in range(256):
            d.line([(0, y), (256, y)], fill=(24 + y // 8, 32 + y // 6, 56 + y // 5))
        d.rectangle([16, 16, 239, 239], outline=(230, 230, 240), width=3)
        d.text((52, 118), "yuris-nx", fill=(240, 240, 250))
    im.save(out_dat, format="JPEG", quality=85, subsampling=2,
            progressive=False, optimize=False)
    sz = os.path.getsize(out_dat)
    if sz > 100 * 1024:
        die(f"icon too large: {sz} bytes (need <100KiB)")
    return sz


def main():
    ap = argparse.ArgumentParser(description="yuris-nx 完整数据 NSP 打包")
    ap.add_argument("--package", required=True, help="package.py 产出的 <game> 目录（含 config.json/pac）")
    ap.add_argument("--elf", required=True, help="yuris-nx.elf（make -f Makefile.switch 产物）")
    ap.add_argument("--keys", required=True, help="prod.keys")
    ap.add_argument("--out", required=True, help="输出 .nsp")
    ap.add_argument("--stage", required=True, help="New ASCII staging directory")
    ap.add_argument("--titleid", required=True)
    ap.add_argument("--title", default="yuris-nx")
    ap.add_argument("--author", default="yuris-nx cleanroom")
    ap.add_argument("--version", default="1.0.0")
    ap.add_argument("--icon", default=None, help="256x256 图标源（png/jpg；缺省生成简洁图标）")
    ap.add_argument("--font", default=None, help="可选字体（romfs/font.ttc）")
    ap.add_argument("--lazy", default="Graphics,Sounds", help="config.lazy_volumes（逗号分隔；空=不加）")
    ap.add_argument("--hacpack", default=None, help="Path to hacpack")
    ap.add_argument("--nstool", default=None)
    ap.add_argument("--verify", action="store_true", help="nstool --verify --listfs")
    ap.add_argument("--keep-stage", action="store_true", help="保留暂存目录（调试/LayeredFS）")
    args = ap.parse_args()

    pkg = Path(args.package).resolve()
    if not (pkg / "config.json").is_file() or not (pkg / "pac").is_dir():
        die(f"--package must contain config.json and pac/: {pkg}")
    elf = Path(args.elf).resolve()
    if not elf.is_file():
        die(f"ELF not found: {elf}")
    keys = Path(args.keys).resolve()
    if not keys.is_file():
        die(f"keys not found: {keys}")
    out = Path(args.out).resolve()
    stage = Path(args.stage).resolve()

    if any(ord(c) > 127 for c in str(stage)):
        die(f"--stage must be pure ASCII (hacpack limitation): {stage}")

    dev = os.environ.get("DEVKITPRO", r"C:\msys64\opt\devkitpro")
    hacpack = args.hacpack or os.environ.get("HACPACK") or shutil.which("hacpack") or ""
    if not os.path.isfile(hacpack):
        die(f"hacpack not found: {hacpack} (use --hacpack)")
    elf2nso = find_tool(["elf2nso"])
    npdmtool = find_tool(["npdmtool"])
    nacptool = find_tool(["nacptool"])
    nstool = args.nstool or find_tool(["nstool"])
    for name, path in (("elf2nso", elf2nso), ("npdmtool", npdmtool), ("nacptool", nacptool)):
        if not path:
            die(f"{name} not found under DEVKITPRO={dev}")

    tid = args.titleid.lower().replace("0x", "")
    if len(tid) != 16:
        die("--titleid must be 16 hex digits")
    tid_int = int(tid, 16)
    tid_bytes = struct.pack("<Q", tid_int)
    lazy = [s.strip() for s in args.lazy.split(",") if s.strip()]

    print(f"[nsp] package={pkg}")
    print(f"[nsp] elf={elf} ({elf.stat().st_size:,} bytes)")
    print(f"[nsp] titleid=0x{tid.upper()} title={args.title!r} author={args.author!r}")
    print(f"[nsp] stage={stage} (ASCII)")

    stage.mkdir(parents=True, exist_ok=False)
    exefs = stage / "exefs"
    romfs = stage / "romfs"
    ctrl = stage / "control"
    nca = stage / "nca"
    tmp = stage / "tmp"
    backup = stage / "backup"
    for d in (exefs, romfs, ctrl, nca, tmp, backup):
        d.mkdir(parents=True, exist_ok=True)

    # ---- romfs：游戏数据（原样拷贝卷；config 覆盖 lazy_volumes） ----
    shutil.copytree(pkg / "pac", romfs / "pac")
    cfg = json.loads((pkg / "config.json").read_text(encoding="utf-8"))
    cfg["volumes"] = ["pac/" + os.path.basename(v) for v in cfg.get("volumes", [])]
    if lazy:
        cfg["lazy_volumes"] = lazy
    else:
        cfg.pop("lazy_volumes", None)
    (romfs / "config.json").write_text(json.dumps(cfg, ensure_ascii=False, indent=1) + "\n",
                                       encoding="utf-8")
    if cfg.get("text_encoding") == "gbk":
        table = pkg / "gbk-table.bin"
        if not table.is_file() or table.stat().st_size != 126 * 190 * 2:
            die("missing or invalid GBK conversion table")
        shutil.copyfile(table, romfs / table.name)
    if args.font:
        if not os.path.isfile(args.font):
            die(f"font not found: {args.font}")
        shutil.copyfile(args.font, romfs / "font.ttc")
    readme = (pkg / "README.txt")
    (romfs / "README.txt").write_text(
        "yuris-nx 完整数据 NSP 内的 RomFS。\n"
        "本包只含用户自备合法游戏数据的原样拷贝与配置；不含引擎代码/资源分发副本。\n"
        f"TitleID: 0x{tid.upper()}\n", encoding="utf-8")

    # ---- exefs：main (elf2nso) + main.npdm (TitleID) ----
    run("elf2nso", [elf2nso, elf, exefs / "main"], quiet=True)
    # SVC wrappers linked into the Switch runtime, including early libnx startup.
    svc_ids = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15,
               19, 20, 21, 22, 23, 24, 26, 27, 28, 29, 30, 31, 33,
               38, 39, 40, 41, 0x52}
    npdm_json = {
        "name": "yuris-nx",
        "title_id": f"0x{tid.upper()}",
        "title_id_range_min": f"0x{tid.upper()}",
        "title_id_range_max": f"0x{tid.upper()}",
        "main_thread_stack_size": "0x00100000",
        "main_thread_priority": 44,
        "default_cpu_id": 0,
        "process_category": 0,
        "is_retail": True,
        "pool_partition": 0,
        "is_64_bit": True,
        "address_space_type": 3,
        "filesystem_access": {"permissions": "0xffffffffffffffff"},
        "service_access": ["*"],
        "service_host": ["*"],
        "kernel_capabilities": [
            {"type": "kernel_flags",
             "value": {"highest_thread_priority": 63, "lowest_thread_priority": 24,
                       "lowest_cpu_id": 0, "highest_cpu_id": 3}},
            {"type": "syscalls", "value": {f"svc{i:02X}": hex(i) for i in sorted(svc_ids)}},
            {"type": "application_type", "value": 1},
            {"type": "min_kernel_version", "value": "0x0030"},
            {"type": "handle_table_size", "value": 1023},
        ],
    }
    npdm_src = stage / "npdm.json"
    npdm_src.write_text(json.dumps(npdm_json, indent=1), encoding="utf-8")
    run("npdmtool", [npdmtool, npdm_src, exefs / "main.npdm"], quiet=True)
    npdm = (exefs / "main.npdm").read_bytes()
    for section, field in (("ACI0", 0x70), ("ACID", 0x78)):
        base = struct.unpack_from("<I", npdm, field)[0]
        off, size = struct.unpack_from("<II", npdm, base + (0x30 if section == "ACI0" else 0x230))
        calls = {(word >> 29) * 24 + bit
                 for word, in struct.iter_unpack("<I", npdm[base+off:base+off+size])
                 if word & 31 == 15 for bit in range(24) if word & (32 << bit)}
        if calls != svc_ids:
            die(f"{section} SVC mismatch: {sorted(calls ^ svc_ids)}")
        if (0x5fff,) not in struct.iter_unpack("<I", npdm[base+off:base+off+size]):
            die(f"{section} missing application program type")
    if tid_bytes not in npdm:
        die("main.npdm does not contain TitleID (ACI0 ProgramID)")

    # ---- control：NACP 16 语言槽 + 图标 ----
    nacp = ctrl / "control.nacp"
    nb = build_nacp(nacptool, args.title, args.author, args.version, tid, nacp)
    for off in (0x3038, 0x3078, 0x30B0):
        if nb[off:off + 8] != tid_bytes:
            die(f"control.nacp TitleID mismatch at 0x{off:x}")
    icon_sz = make_icon(args.icon, ctrl / "icon_AmericanEnglish.dat")
    print(f"[nsp] control.nacp=16384B icon={icon_sz}B")

    # ---- NCA x3 ----
    base = ["-k", keys, "--tempdir", tmp, "--backupdir", backup,
            "--ncadir", nca, "-o", nca]
    run("program NCA", [hacpack, "--type", "nca", "--ncatype", "program",
                        "--titleid", tid, "--exefsdir", exefs, "--romfsdir", romfs, *base])
    ncas = sorted(nca.glob("*.nca"), key=lambda p: p.stat().st_size, reverse=True)
    if len(ncas) != 1:
        die(f"expected 1 NCA after program, got {len(ncas)}")
    program = ncas[0]
    run("control NCA", [hacpack, "--type", "nca", "--ncatype", "control",
                        "--titleid", tid, "--romfsdir", ctrl, *base])
    ncas = sorted(nca.glob("*.nca"), key=lambda p: p.stat().st_size, reverse=True)
    if len(ncas) != 2:
        die(f"expected 2 NCAs after control, got {len(ncas)}")
    program = ncas[0]
    control = ncas[1]
    run("meta NCA", [hacpack, "--type", "nca", "--ncatype", "meta",
                     "--titleid", tid, "--titletype", "application", "--titleversion", "0",
                     "--programnca", program, "--controlnca", control, *base])
    ncas = sorted(nca.glob("*.nca"), key=lambda p: p.stat().st_size, reverse=True)
    others = [p for p in ncas if p not in (program, control)]
    if len(others) != 1:
        die(f"expected 1 meta NCA, got {len(others)}")
    meta = others[0]
    print(f"[nsp] NCA program={program.stat().st_size:,}B control={control.stat().st_size:,}B "
          f"meta={meta.stat().st_size:,}B")

    # ---- PFS0: [Program, Meta, Control] ----
    out.parent.mkdir(parents=True, exist_ok=True)
    pfs0_write(out, [program, meta, control])
    size = out.stat().st_size
    print(f"[nsp] NSP -> {out} ({size:,} bytes = {size/2**30:.2f} GiB)")

    manifest = {
        "schema": SCHEMA,
        "title_id": f"0x{tid.upper()}",
        "title": args.title,
        "author": args.author,
        "version": args.version,
        "created_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "nsp": {"path": out.name, "size": size, "sha256": sha256_file(out)},
        "nca": {"program": program.name, "control": control.name, "meta": meta.name},
        "romfs": {"config": cfg, "font": bool(args.font)},
        "fat32_ok": size <= 0xFFFFFFFF,
    }
    manifest_path = out.with_suffix(out.suffix + ".manifest.json")
    manifest_path.write_text(json.dumps(manifest, ensure_ascii=False, indent=1) + "\n",
                             encoding="utf-8")
    sums = out.with_suffix(out.suffix + ".sha256")
    sums.write_text(f"{manifest['nsp']['sha256']}  {out.name}\n", encoding="utf-8")
    print(f"[nsp] sha256={manifest['nsp']['sha256']}")
    if size > 0xFFFFFFFF:
        print("[nsp] WARNING: >4GiB-1; FAT32 SD cannot hold this file (use USB install)")

    # ---- nstool verify（NSP + 三个 NCA；自签签名 FAIL 属正常） ----
    if args.verify:
        if not nstool:
            die("nstool not found (use --nstool)")

        def verify_one(tag, path, expect, ctype, check_tid=True):
            text = run(f"nstool {tag}", [nstool, "-k", keys, "--verify", "--listfs", path],
                       quiet=True)
            low = text.lower()
            problems = []
            if check_tid and f"0x{tid}" not in low:
                problems.append("ProgID/TitleID")
            if ctype and ctype.lower() not in low:
                problems.append(f"Content Type {ctype}")
            for e in expect:
                if e.lower() not in low:
                    problems.append(e)
            for line in text.splitlines():
                if "ProgID" in line:
                    print(f"[nsp] {tag}: " + line.strip())
            if problems:
                die(f"nstool {tag} missing: {problems}")
            mp = out.with_suffix(out.suffix + f".nstool-{tag}.txt")
            mp.write_text(text, encoding="utf-8")
            print(f"[nsp] {tag}: OK (ProgID 0x{tid.upper()}, {len(expect)} expected entries)")

        romfs_expected = ["main", "main.npdm", "config.json", "pac/"] + \
                         [os.path.basename(v) for v in cfg["volumes"]]
        verify_one("nsp", out, [], "", check_tid=False)
        verify_one("program", program, romfs_expected, "Program")
        verify_one("control", control, ["control.nacp", "icon_AmericanEnglish.dat"], "Control")
        verify_one("meta", meta, [f"Application_{tid}.cnmt"], "Meta")
        print("[nsp] verify: all nstool rc=0 (self-signed signature FAILs are expected)")

    # ---- 清理暂存（默认）；保留产物清单 ----
    if not args.keep_stage:
        shutil.rmtree(stage, ignore_errors=True)
        print(f"[nsp] cleaned stage {stage}")
    else:
        print(f"[nsp] stage kept: {stage}")
    print(f"[nsp] done: {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
