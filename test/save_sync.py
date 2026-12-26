"""Java 11 + real PC companion over loopback. No Android SDK or game files needed."""
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import runpy
import shutil
import socket
import subprocess
import sys
import tempfile
from unittest.mock import patch
import zipfile

ROOT = Path(__file__).resolve().parents[1]
PC = ROOT.parent / "NativeJP"
CLIENT = PC / "sync_saves.py" if (PC / "sync_saves.py").is_file() else ROOT / "tools/pc-save-sync/sync_saves.py"
LLVM = PC / "AC4-Port/local/tools/llvm-mingw-20260908-ucrt-x86_64/python/bin/python.exe"
JAVA = ROOT / "java/dev/glint/acfajp/SaveSync.java"
A, B, C, D, E = ("BLJM60066-GAME%02d" % i for i in range(5))
BASE = 1700000000123
HARNESS = r"""
import dev.glint.acfajp.SaveSync;
import java.io.*;
import java.util.Arrays;

public class Harness {
    public static void main(String[] args) throws Exception {
        File root = new File("tablet"), backups = new File("savedata_backups");
        assert SaveSync.isValidSaveDirName("A_1-Z");
        assert SaveSync.isValidSaveDirName("A".repeat(31));
        for (String n : Arrays.asList("", "A".repeat(32), "bad", "A/1", "..", "Ａ"))
            assert !SaveSync.isValidSaveDirName(n);
        for (String n : Arrays.asList("PARAM.SFO", "ICON0.PNG", "ICON1.PAM", "PIC1.PNG",
                                     "SND0.AT3", "ABC_12-3.XYZ", "DATA"))
            assert SaveSync.isValidSaveFileName(n);
        for (String n : Arrays.asList("PARAM.PFD", "abcdef", "../A", "A..X", "ABCD.EFGH", "A\\B"))
            assert !SaveSync.isValidSaveFileName(n);
        SaveSync.repairInterrupted(root);
        assert new File(root, "BLJM60066-GAME00/PARAM.SFO").isFile();
        assert !new File(root, ".OTHER.new").exists();
        assert !new File(root, ".BLJM60066-GAME00.old").exists();
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        assert SaveSync.exportAllToZip(root, bytes) == 2;
        File clone = new File("clone");
        assert SaveSync.importFromZip(clone, backups, new ByteArrayInputStream(bytes.toByteArray())) == 2;
        try (SaveSync.SyncServer server = new SaveSync.SyncServer(root, backups)) {
            try (SaveSync.SyncServer second = new SaveSync.SyncServer(clone, backups)) {
                assert second.port() != server.port();
            }
            System.out.println(server.port() + " " + server.pin());
            System.out.flush();
            System.in.read();
        }
    }
}
"""


def seed(root, name, data, when):
    d = root / name
    d.mkdir(parents=True, exist_ok=True)
    for file, content in (("PARAM.SFO", b"meta:" + data), ("SAVE.DAT", data)):
        path = d / file
        path.write_bytes(content)
        ns = (when - (5000 if file == "PARAM.SFO" else 0)) * 1000000
        os.utime(path, ns=(ns, ns))


def check(root, slot, data, when):
    for file, expected in (("PARAM.SFO", b"meta:" + data), ("SAVE.DAT", data)):
        f = root / slot / file
        assert f.read_bytes() == expected
        assert f.stat().st_mtime_ns // 1000000 == when - (5000 if file == "PARAM.SFO" else 0)
    assert not list(root.glob(".*.new")) and not list(root.glob(".*.old"))


def make_zip(entries):
    buf = io.BytesIO()
    try:
        import zlib  # noqa: F401
        comp = zipfile.ZIP_DEFLATED
    except ImportError:
        comp = zipfile.ZIP_STORED
    with zipfile.ZipFile(buf, "w", comp) as z:
        for name, data in entries:
            z.writestr(name, data)
    return buf.getvalue()


def run(tmp, java):
    tablet, pc = tmp / "tablet", tmp / "pc/savedata"
    line = java.stdout.readline().strip()
    assert line, "Java server failed to start"
    port, pin = line.split()
    assert len(pin) == 6 and pin.isdigit()
    check(tablet, A, b"tablet", BASE)
    check(tmp / "clone", A, b"tablet", BASE)
    check(tmp / "clone", B, b"second", BASE)
    assert not (tmp / "clone/INCOMPLETE").exists()
    print("PASS offline round-trip and interrupted commit repair")

    def api(path, body=None, key=pin, status=200, headers=None):
        conn = http.client.HTTPConnection("127.0.0.1", int(port), timeout=10)
        try:
            conn.request("GET" if body is None else "POST", path, body,
                         headers or ({"X-Sync-Pin": key} if key else {}))
            response = conn.getresponse()
            result = response.read()
            assert response.status == status, (path, response.status, result[:200])
            return result
        finally:
            conn.close()

    def client(mode, python=sys.executable):
        args = [str(python), "-X", "utf8", str(CLIENT), "--host", "127.0.0.1:" + port,
                "--pin", pin, "--pc-dir", str(pc), "--mode", mode]
        result = subprocess.run(args, capture_output=True, encoding="utf-8", timeout=20)
        assert result.returncode == 0, (result.stdout, result.stderr)
        return result.stdout

    page = api("/", key=None).decode()
    assert "下载全部存档 ZIP" in page
    if shutil.which("node"):
        subprocess.run(["node", "--check"], check=True,
                       input=page.split("<script>")[1].split("</script>")[0].encode())
    for path in ("/api/manifest", "/api/download?dir=*", "/api/upload"):
        api(path, b"" if "upload" in path else None, key="wrong", status=403)
    doc = json.loads(api("/api/manifest?pin=" + pin, key=None))
    assert doc["version"] == "0.13" and doc["app"] == "ACFA-Perf" and len(doc["saves"]) == 2
    info = doc["saves"][0]
    assert info["dir"] == A and info["totalBytes"] == 17 and info["mtimeMs"] == BASE
    assert info["files"][1] == dict(name="SAVE.DAT", size=6, mtimeMs=BASE,
                                    sha256=hashlib.sha256(b"tablet").hexdigest())
    with zipfile.ZipFile(io.BytesIO(api("/api/download?dir=*"))) as z:
        assert len(z.infolist()) == 4 and z.testzip() is None
        assert all(i.compress_type == zipfile.ZIP_STORED for i in z.infolist())
    print("PASS browser, PIN rejection, manifest hashes, stored download")

    seed(pc, A, b"pc", BASE + 10000)
    assert "PC较新" in client("status")
    tool = runpy.run_path(str(CLIENT))
    assert tool["backup_dir"](tool["DEFAULT"]) == tool["GAME"] / "savedata_backups"
    with patch("shutil.which", return_value="adb"), patch("subprocess.run") as adb:
        adb.return_value.stdout = "List of devices attached\nTEST\tdevice\n"
        assert tool["usb"]() == "127.0.0.1:18765"
        assert adb.call_args.args[0] == ["adb", "forward", "tcp:18765", "tcp:18765"]
    local = tool["scan"](pc)[A]
    try:
        tool["install"](pc, info, local, make_zip([(A + "/PARAM.SFO", b"wrong"), (A + "/SAVE.DAT", b"bad")]))
    except ValueError:
        check(pc, A, b"pc", BASE + 10000)
    else:
        raise AssertionError("PC installed a mismatched download")
    print("PASS simulated adb forward and refusal of mismatched PC download")
    alt = LLVM if os.name == "nt" and LLVM.is_file() else sys.executable
    client("push", alt)
    check(tablet, A, b"pc", BASE + 10000)
    with zipfile.ZipFile(next((tmp / "savedata_backups").glob(A + "-*.zip"))) as z:
        assert z.read(A + "/SAVE.DAT") == b"tablet"
    seed(tablet, A, b"tablet2", BASE + 20000)
    client("pull", alt)
    check(pc, A, b"tablet2", BASE + 20000)
    check(pc, B, b"second", BASE)
    with zipfile.ZipFile(next((pc.parent / "savedata_backups").glob(A + "-*.zip"))) as z:
        assert z.read(A + "/SAVE.DAT") == b"pc"
    print("PASS push/pull, replacement, backups and mtimes with", alt)

    seed(pc, A, b"new pc", BASE + 30000)
    seed(tablet, B, b"new tablet", BASE + 30000)
    seed(pc, C, b"conflict pc", BASE)
    seed(tablet, C, b"conflict tablet", BASE + 2000)
    seed(pc, D, b"pc only", BASE)
    seed(tablet, E, b"tablet only", BASE)
    report = client("smart")
    for label in ("平板较新", "PC较新", "仅平板有", "仅PC有", "内容不同", "已跳过"):
        assert label in report
    check(tablet, A, b"new pc", BASE + 30000)
    check(pc, B, b"new tablet", BASE + 30000)
    check(pc, C, b"conflict pc", BASE)
    check(tablet, C, b"conflict tablet", BASE + 2000)
    check(tablet, D, b"pc only", BASE)
    check(pc, E, b"tablet only", BASE)
    assert client("smart").count("一致") == 4
    print("PASS bidirectional merge, idempotence, 2-second conflict skip")

    before = api("/api/manifest")
    valid = [(A + "/PARAM.SFO", b"new")]
    (tablet / A / "unexpected.txt").write_bytes(b"keep")
    api("/api/upload", make_zip(valid), status=400)
    assert (tablet / A / "unexpected.txt").read_bytes() == b"keep"
    (tablet / A / "unexpected.txt").unlink()
    for entry in ("../evil", "/A/PARAM.SFO", "bad/PARAM.SFO", "A/B/C", "A\\B", A + "/PARAM.PFD",
                  "INCOMPLETE/DATA", "A/../evil", "C:/PARAM.SFO", "X" * 32 + "/PARAM.SFO"):
        api("/api/upload", make_zip(valid + [(entry, b"bad")]), status=400)
    api("/api/upload", make_zip(valid + [(A + "/F%d" % i, b"") for i in range(256)]), status=400)
    api("/api/upload", make_zip(valid + [(A + "/DATA", bytes(64 << 20))]), status=400)
    api("/api/upload", make_zip(valid)[:-12], status=400)
    api("/api/upload", b"", headers={"Content-Length": str((64 << 20) + 1), "X-Sync-Pin": pin}, status=413)
    assert before == api("/api/manifest") and not (tmp / "evil").exists()
    assert not list(tablet.glob(".*.new")) and not list(tablet.glob("*.tmp"))
    for i in range(11):
        body = make_zip([(A + "/", b""), (A + "/PARAM.SFO", str(i).encode()), ("TEST/PARAM.SFO", b"ok")])
        assert json.loads(api("/api/upload", body)) == {"ok": True, "imported": [A, "TEST"]}
    assert len(list((tmp / "savedata_backups").glob("*.zip"))) == 10
    print("PASS malformed paths, limits, truncated ZIP, multi-slot upload, backup retention")
    with socket.create_connection(("127.0.0.1", int(port)), timeout=3) as idle:
        idle.sendall(b"GET /")
        java.stdin.write("\n")
        java.stdin.flush()
        assert java.wait(timeout=4) == 0
    print("PASS shutdown with incomplete HTTP request")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="acfa-sync-") as folder:
        tmp = Path(folder)
        tablet = tmp / "tablet"
        seed(tablet, "." + A + ".new", b"tablet", BASE)
        seed(tablet, "." + A + ".old", b"old", BASE - 5000)
        seed(tablet, B, b"second", BASE)
        (tablet / ".OTHER.new").mkdir()
        (tablet / "INCOMPLETE").mkdir()
        (tmp / "Harness.java").write_text(HARNESS, encoding="utf-8")
        subprocess.run(["javac", "--release", "11", "-encoding", "UTF-8", "-Xlint:all", "-Werror",
                        "-d", folder, str(JAVA), str(tmp / "Harness.java")], check=True)
        with subprocess.Popen(["java", "-ea", "-cp", folder, "Harness"], cwd=tmp, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, text=True) as java:
            try:
                run(tmp, java)
            finally:
                if java.poll() is None:
                    java.kill()
