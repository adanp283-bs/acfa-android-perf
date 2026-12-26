#!/usr/bin/env python3
"""ACFA 0.13 — sync complete BLJM slots over USB or trusted LAN."""
import argparse
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import time
from urllib.parse import urlsplit
import zipfile

SCRIPT_DIR = Path(__file__).resolve().parent
DEFAULT = Path(os.environ.get("ACFA_PC_SAVEDATA") or (SCRIPT_DIR / "work/ACFA/hdd0/home/00000001/savedata"))
LIMIT = 64 << 20
SFO = "PARAM.SFO"
SLOT = re.compile(r"BLJM[A-Z0-9_-]{0,27}")
FILE = re.compile(r"[A-Z0-9_-]{1,8}(?:\.[A-Z0-9_-]{1,3})?")
DEVICES = re.compile(r"(?:CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9])(?:\..*)?")


def valid_file(name):
    return FILE.fullmatch(name) and name != "PARAM.PFD" and not DEVICES.fullmatch(name)


def linked(path):
    return path.is_symlink() or getattr(path, "is_junction", lambda: False)()


def backup_dir(root):
    if root.parts[-4:] == ("hdd0", "home", "00000001", "savedata"):
        return root.parents[3] / "savedata_backups"
    return root.parent / "savedata_backups"


def scan_slot(path):
    if linked(path) or not path.is_dir() or not (path / SFO).is_file():
        raise ValueError(f"{path.name} 不是完整的本地存档")
    files = []
    total = 0
    for f in sorted(path.iterdir()):
        if linked(f) or not f.is_file() or not valid_file(f.name):
            raise ValueError(f"存档含无法安全同步的文件 {f}")
        stat = f.stat()
        total += stat.st_size
        if total > LIMIT or len(files) >= 256:
            raise ValueError(f"{path.name} 超过同步限制")
        digest = hashlib.sha256()
        with f.open("rb") as data:
            for chunk in iter(lambda: data.read(65536), b""):
                digest.update(chunk)
        files.append(dict(name=f.name, size=stat.st_size, mtimeMs=stat.st_mtime_ns // 1000000,
                          sha256=digest.hexdigest()))
    return dict(dir=path.name, files=files, totalBytes=total, mtimeMs=max(f["mtimeMs"] for f in files))


def scan(root):
    root.mkdir(parents=True, exist_ok=True)
    return {d.name: scan_slot(d) for d in root.iterdir()
            if SLOT.fullmatch(d.name) and not linked(d) and (d / SFO).is_file()}


def signature(slot):
    return {f["name"]: f["sha256"] for f in slot["files"]}


def status(pc, tablet):
    if pc is None:
        return "仅平板有"
    if tablet is None:
        return "仅PC有"
    if signature(pc) == signature(tablet):
        return "一致"
    delta = pc["mtimeMs"] - tablet["mtimeMs"]
    if abs(delta) <= 2000:
        return "内容不同"
    return "PC较新" if delta > 0 else "平板较新"


def timestamp(slot):
    return time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(slot["mtimeMs"] / 1000)) if slot else "—"


def pack(path, slot):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_STORED) as z:
        for f in slot["files"]:
            name = f["name"]
            data = (path / name).read_bytes()
            if hashlib.sha256(data).hexdigest() != f["sha256"]:
                raise ValueError("PC 存档发生变化，请退出游戏后重试")
            info = zipfile.ZipInfo(path.name + "/" + name, time.localtime(max(315619200, f["mtimeMs"] / 1000))[:6])
            # Standard NTFS extra field preserves milliseconds and UTC across Java/Python.
            ticks = (f["mtimeMs"] + 11644473600000) * 10000
            info.extra = struct.pack("<HHIHHQQQ", 10, 32, 0, 1, 24, ticks, ticks, ticks)
            z.writestr(info, data, compress_type=zipfile.ZIP_STORED)
    return buf.getvalue()


def backup(root, slot):
    folder = backup_dir(root)
    folder.mkdir(parents=True, exist_ok=True)
    if linked(folder):
        raise ValueError("备份目录不能是链接")
    data = pack(root / slot["dir"], slot)
    stem = slot["dir"] + time.strftime("-%Y%m%d-%H%M%S")
    dest = folder / (stem + ".zip")
    index = 0
    while dest.exists():
        index += 1
        dest = folder / f"{stem}-{index}.zip"
    with dest.open("xb") as out:
        out.write(data)
        out.flush()
        os.fsync(out.fileno())
    print("  已备份", dest)


def install(root, slot, previous, data):
    name = slot["dir"]
    if not SLOT.fullmatch(name):
        raise ValueError("非法存档目录")
    current = root / name
    staged = root / ("." + name + ".new")
    old = root / ("." + name + ".old")
    if linked(current) or os.path.lexists(old) or os.path.lexists(staged):
        raise ValueError(f"{name} 有未完成的存档操作，请检查目录")
    expected = {f["name"]: f for f in slot["files"]}
    if SFO not in expected or len(expected) != len(slot["files"]) or not all(map(valid_file, expected)):
        raise ValueError("平板存档清单无效")
    with zipfile.ZipFile(io.BytesIO(data)) as z:
        entries = z.infolist()
        if (len(entries) != len(expected) or len(entries) > 256 or
                {e.orig_filename for e in entries} != {name + "/" + f for f in expected} or
                sum(e.file_size for e in entries) > LIMIT):
            raise ValueError("ZIP 与存档清单不符")
        staged.mkdir()
        try:
            for filename in sorted(expected, key=lambda f: f == SFO):
                meta = expected[filename]
                content = z.read(name + "/" + filename)
                if len(content) != meta["size"] or hashlib.sha256(content).hexdigest() != meta["sha256"]:
                    raise ValueError("平板存档已改变或传输不完整")
                dest = staged / (".marker" if filename == SFO else filename)
                dest.write_bytes(content)
                ns = meta["mtimeMs"] * 1000000
                os.utime(dest, ns=(ns, ns))
            (staged / ".marker").rename(staged / SFO)
            if (scan_slot(current) if current.exists() else None) != previous:
                raise ValueError("PC 存档发生变化，已取消覆盖")
            if previous:
                backup(root, previous)
                current.rename(old)
            try:
                staged.rename(current)
            except OSError:
                if previous:
                    old.rename(current)
                raise
            if previous:
                shutil.rmtree(old)
        finally:
            if staged.exists():
                shutil.rmtree(staged)


def find_adb():
    found = shutil.which("adb")
    if found:
        return found
    for env in ("ANDROID_SDK_ROOT", "ANDROID_HOME"):
        root = os.environ.get(env)
        if root:
            cand = Path(root) / "platform-tools" / ("adb.exe" if os.name == "nt" else "adb")
            if cand.is_file():
                return str(cand)
    return None


def usb():
    adb = find_adb()
    if adb:
        try:
            def run(*args):
                return subprocess.run([adb, *args], capture_output=True, check=True,
                                      timeout=12, text=True).stdout
            devices = [row.split()[0] for row in run("devices").splitlines() if row.endswith("\tdevice")]
            if len(devices) == 1:
                run("forward", "tcp:18765", "tcp:18765")
                print("已连接 USB 转发端口 18765")
                return "127.0.0.1:18765"
        except (OSError, subprocess.SubprocessError):
            pass
    return None


class Tablet:
    def __init__(self, host, pin):
        url = urlsplit(host if "://" in host else "http://" + host)
        if (url.scheme != "http" or not url.hostname or url.username or url.path not in ("", "/")
                or url.query or url.fragment or not re.fullmatch("[0-9]{6}", pin)):
            raise ValueError("请检查平板地址和 6 位配对码")
        self.host, self.port, self.pin = url.hostname, url.port or 18765, pin

    def request(self, path, body=None):
        conn = http.client.HTTPConnection(self.host, self.port, timeout=30)
        try:
            headers = {"X-Sync-Pin": self.pin, "Content-Type": "application/zip"}
            conn.request("GET" if body is None else "POST", "/api/" + path, body, headers)
            result = conn.getresponse()
            if result.status == 403:
                raise ValueError("配对码错误，请查看平板上的 6 位 PIN")
            if result.status != 200:
                raise ValueError(f"平板返回 HTTP {result.status}，请检查文件和存储空间")
            data = result.read(LIMIT + 1048577)
            if len(data) > LIMIT + 1048576:
                raise ValueError("下载超过大小限制")
            return data
        finally:
            conn.close()

    def manifest(self):
        doc = json.loads(self.request("manifest"))
        if doc.get("app") != "ACFA-Perf":
            raise ValueError("不是 ACFA 存档服务")
        return {s["dir"]: s for s in doc["saves"] if SLOT.fullmatch(s["dir"])}

    def push(self, path, local, previous):
        data = pack(path, local)
        if len(data) > LIMIT:
            raise ValueError("上传 ZIP 超过 64 MiB")
        if self.manifest().get(path.name) != previous:
            raise ValueError("平板存档已改变，请重新比较")
        reply = json.loads(self.request("upload", data))
        if not reply.get("ok") or reply.get("imported") != [path.name]:
            raise ValueError("平板未确认导入")


def sync(root, tablet, remote, mode):
    local = scan(root)
    names = sorted(local.keys() | remote.keys())
    print("\n存档目录                         PC 修改时间           平板修改时间          状态")
    for name in names:
        a, b = local.get(name), remote.get(name)
        print(f"{name:31}  {timestamp(a):19}   {timestamp(b):19}   {status(a, b)}")
    if not names:
        print("未找到 BLJM 存档")
        return
    if not mode:
        print("\n1 智能同步（取较新）   2 平板 → PC   3 PC → 平板   4 仅查看")
        mode = {"1": "smart", "2": "pull", "3": "push", "4": "status"}.get(input("选择 [4] ").strip(), "status")
    if mode == "status":
        return
    count = 0
    for name in names:
        a, b = local.get(name), remote.get(name)
        state = status(a, b)
        if state == "一致":
            continue
        direction = mode
        if mode == "smart":
            if state == "内容不同":
                print(name, "时间相差不超过 2 秒，内容不同，已跳过。请手动确认方向。")
                continue
            direction = "pull" if state in ("平板较新", "仅平板有") else "push"
        if direction == "pull" and b:
            install(root, b, a, tablet.request("download?dir=" + name))
            print(name, "平板 → PC")
        elif direction == "push" and a:
            tablet.push(root / name, a, b)
            print(name, "PC → 平板")
        else:
            continue
        count += 1
    print(f"已同步 {count} 组存档")


def main():
    parser = argparse.ArgumentParser(description="ACFA 平板存档同步")
    parser.add_argument("--pc-dir", type=Path, default=DEFAULT)
    parser.add_argument("--host", help="平板地址，默认端口 18765")
    parser.add_argument("--pin")
    parser.add_argument("--mode", choices=("smart", "pull", "push", "status"))
    args = parser.parse_args()
    print("请先退出 PC 游戏，在平板启动页打开「同步 PC 存档」，并保持窗口开启。")
    address = args.host or usb()
    if not address:
        address = input("请输入平板地址（如 192.168.1.25） ").strip()
    pin = args.pin or input("6 位配对码 ").strip()
    tablet = Tablet(address, pin)
    try:
        remote = tablet.manifest()
    except (OSError, http.client.HTTPException):
        if args.host or address != "127.0.0.1:18765":
            raise
        tablet = Tablet(input("USB 连接失败，请输入平板 Wi-Fi 地址 ").strip(), pin)
        remote = tablet.manifest()
    sync(args.pc_dir.absolute(), tablet, remote, args.mode)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, TypeError, EOFError, http.client.HTTPException,
            zipfile.BadZipFile, RuntimeError, OverflowError) as exc:
        sys.exit(f"同步失败，请检查连接和存档。{exc}")
