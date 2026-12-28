"""Drive the registered stream handler in fresh processes against the same SD tree."""

from hashlib import sha256
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[6]
GOLDEN = json.loads((ROOT / "contracts/device_link/file/vectors/golden.json").read_text())
V = {key: bytes.fromhex(value) for key, value in GOLDEN.items() if key != "invalid"}
BLOCK = 262144
ID = bytes(range(16))
DATA = bytes(range(256)) * 1024


def digest(data):
    return sha256(data).digest()


def frame(op, payload=b""):
    return struct.pack("<HB", len(payload) + 1, op) + payload


HEARTBEAT = V["preparing"]


def path(name):
    raw = name.encode() if isinstance(name, str) else name
    return struct.pack("<H", len(raw)) + raw


def error(code):
    return frame(11, bytes([code]))


def request(op, name, data, offset=0, resume=False, epoch=(2, 5), identity=ID):
    content_hash = digest(data) if op == 3 or resume else bytes(32)
    return frame(op, identity + path(name) + struct.pack("<IIBQ", *epoch, resume, len(data))
                 + content_hash + struct.pack("<Q", offset) + digest(data[:offset]))


def ready(name, data, offset=0):
    return frame(5, struct.pack("<QQ", len(data), offset) + digest(data)
                 + digest(data[:offset]) + path(name))


def chunks(content):
    return b"".join(frame(6, content[i:i + 4096]) for i in range(0, len(content), 4096))


def finish(content):
    return frame(8, digest(content))


def complete(name):
    return frame(9, path(name))


def cancel(name, identity=ID):
    return frame(10, identity + path(name))


def wallpaper_info(sd_ready):
    return frame(12, struct.pack("<HHBB", 368, 448, 1, sd_ready) + path("测.jpg"))


def wallpaper_apply(name, content, size=None, checksum=None):
    size = len(content) if size is None else size
    checksum = digest(content) if checksum is None else checksum
    return frame(14, path(name) + struct.pack("<Q", size) + checksum)


def peer(root, message, mode="", log=None):
    result = subprocess.run([sys.argv[1], root, mode], input=message, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, timeout=10)
    assert result.returncode == 0, (result.returncode, result.stderr.decode(errors="replace"))
    if log is not None:
        lines = result.stderr.decode("ascii").splitlines()
        assert len(lines) == 1, lines
        match = re.fullmatch(
            r"file summary op=(get|put) bytes=(\d+) elapsed_ms=(\d+) bytes_per_sec=(\d+) outcome=(\d+)",
            lines[0])
        assert match, lines
        op, count, elapsed_ms, bps, outcome = match.groups()
        assert (op, int(count), int(outcome)) == log, lines
        assert int(bps) == (int(count) * 1000 // int(elapsed_ms) if int(elapsed_ms) else 0)
    return result.stdout


def test_storage(root):
    put = request(3, "upload.txt", b"abc")
    for mode in ("before_mount", "no_card"):
        assert peer(root, V["list_root"], mode) == error(2), mode
        assert peer(root, put, mode) == error(2), mode
        assert not any(root.iterdir()), mode
    assert peer(root, put, "remount") == V["error_stale"]
    assert not any(root.iterdir())

    # Sparse files exercise the 64-bit host browse path without transferring data.
    for size in (2**31 - 1, 2**31, 2**32 - 1, 2**32 + 17):
        with (root / "large").open("wb") as stream:
            stream.truncate(size)
        stat = peer(root, frame(2, path("large")))
        assert stat[2] == 2 and struct.unpack_from("<Q", stat, 4)[0] == size
        assert peer(root, V["list_root"])[37:] == stat


def test_vectors(root):
    (root / "A").mkdir()
    listing = peer(root, V["list_root"])
    assert listing[:37] == V["list_response"]
    assert listing[37:41] == bytes.fromhex("11000201")
    assert listing[53:] == path("A")
    assert peer(root, V["stat_request"]) == error(5)
    assert peer(root, V["put"] + V["data"] + V["finish"], "lost_ready") == b""
    assert peer(root, V["put"] + V["data"] + V["finish"], "lost_complete") == V["ready"]
    target = root / "A/测.txt"
    assert target.read_bytes() == b"abc"
    os.utime(target, (0x67748580, 0x67748580))
    assert peer(root, V["stat_request"]) == V["stat_response"]
    assert peer(root, V["get"] + V["complete"], "buffered") == V["ready"] + V["data"] + V["finish"]
    assert peer(root, V["get"] + complete("wrong")) == V["ready"] + V["data"] + V["finish"] + error(1)
    assert peer(root, V["put"]) == V["complete"]
    assert peer(root, V["cancel_request"]) == V["complete"]
    assert peer(root, V["cancel_request"], "other") == V["cancel_response"]
    assert peer(root, V["put"], "other") == ready("A/测 (1).txt", b"abc")
    assert peer(root, V["cancel_request"], "other") == V["cancel_response"]
    assert peer(root, V["list_root"])[:37] == V["list_response"]
    assert peer(root, V["list_root"], "unknown")[20:36] == bytes(16)
    for vector in GOLDEN["invalid"]:
        result = peer(root, bytes.fromhex(vector))
        assert result == (b"" if vector == "020006" else error(1)), vector


def test_resume(root):
    name = "文档📁.bin"
    content = DATA + DATA
    checkpoint = V["checkpoint"]
    last = frame(7, struct.pack("<Q", len(content)))
    start = request(3, name, content)
    retry = request(3, name, content, resume=True, epoch=(17, 100))
    assert peer(root, retry) == V["error_stale"]
    paused = BLOCK + 123
    interrupted = start + chunks(content[:paused]) + frame(6, b"truncated")[:-1]
    assert peer(root, interrupted, log=("put", paused, 13)) == ready(name, content) + checkpoint
    assert peer(root, cancel(name), "other") == V["cancel_response"]
    assert peer(root, cancel("other")) == V["cancel_response"]
    assert peer(root, cancel(name, bytes(16))) == V["cancel_response"]
    assert peer(root, request(3, name, DATA)) == V["error_stale"]
    assert peer(root, retry, "disconnect") == b""
    saved = request(3, name, content, BLOCK, True)
    assert peer(root, saved[:-1] + b"x") == error(8)
    assert peer(root, saved) == ready(name, content, paused)
    assert peer(root, request(3, name, content[:-1] + b"x", paused, True)) == V["error_stale"]
    assert peer(root, retry + chunks(content[paused:]), log=("put", len(content) - paused, 13)) == (
        ready(name, content, paused) + last)
    assert not (root / name).exists()
    assert peer(root, retry + finish(content), "published") == (
        ready(name, content, 2 * BLOCK) + complete(name))
    assert (root / name).read_bytes() == content
    assert peer(root, retry, "replay", log=("put", 0, 0)) == complete(name)
    download = request(4, name, content)
    assert peer(root, download) == ready(name, content) + chunks(DATA)
    assert peer(root, download + last) == ready(name, content) + chunks(DATA) + error(1)
    resumed = request(4, name, content, BLOCK, True, (1, 0))
    assert peer(root, resumed + last + complete(name), log=("get", len(DATA), 0)) == (
        ready(name, content, BLOCK) + chunks(DATA) + finish(content))
    # Resumed download aborting after DATA still reports only new DATA bytes.
    assert peer(root, resumed, log=("get", len(DATA), 13)) == (
        ready(name, content, BLOCK) + chunks(DATA))
    partial = request(4, name, content, BLOCK - 17, True)
    assert peer(root, partial + checkpoint + last + complete(name)) == (
        ready(name, content, BLOCK - 17) + chunks(DATA[-17:]) + chunks(DATA) + finish(content))
    assert peer(root, resumed[:-1] + b"x") == error(8)
    assert peer(root, request(4, name, content[:-1] + b"x", BLOCK, True)) == error(8)
    assert peer(root, download, "disconnect") == b""
    assert peer(root, download, "recording") == error(3)
    assert peer(root, download, "fault") == ready(name, content) + V["error_stale"]
    assert peer(root, download, "mutate") == ready(name, content) + V["error_stale"]
    assert peer(root, download, "remount") == V["error_stale"]
    assert peer(root, request(4, name, content, epoch=(1, 1))) == V["error_stale"]


def test_pause(root):
    name = "pause"
    content = DATA + b"end"
    retry = request(3, name, content, resume=True)
    assert peer(root, request(3, name, content)) == ready(name, content)
    assert peer(root, retry + chunks(DATA[:17]) + error(8)) == ready(name, content)
    offset = BLOCK - 17
    assert peer(root, retry + chunks(content[:offset]), "pause") == ready(name, content)
    resumed = request(3, name, content, offset, True)
    expected = ready(name, content, offset)
    assert peer(root, resumed[:-1] + b"x") == error(8)
    assert peer(root, request(3, name, content, offset + 1, True)) == V["error_stale"]
    assert peer(root, resumed + chunks(content[offset:])) == expected + error(1)
    for failure in ("data_sync_failure", "sync_failure", "stale_on_close", "stale_on_sync"):
        assert peer(root, resumed + chunks(DATA[-17:-1]), failure) == expected
        assert peer(root, retry) == expected
    assert peer(root, resumed + chunks(DATA[-17:]), "pause") == expected + V["checkpoint"]
    assert peer(root, retry + chunks(b"bad")) == ready(name, content, BLOCK)
    assert peer(root, retry + chunks(b"end"), "pause") == ready(name, content, BLOCK)
    assert peer(root, retry + finish(content)) == ready(name, content, len(content)) + complete(name)
    assert (root / name).read_bytes() == content


def test_preparation(root):
    name = "slow"
    content = DATA + DATA
    start = request(3, name, content)
    assert peer(root, start + chunks(DATA)) == ready(name, content) + V["checkpoint"]

    # The peer knows only the first ten seconds of a 64-second saved prefix.
    split = 10 * 4096
    retry = request(3, name, content, split, True)
    journal = next((root / "MTXFER").glob("*.meta"))
    saved = journal.read_bytes()
    assert peer(root, retry, "lost_heartbeat") == b""
    prepared = HEARTBEAT * 4 + ready(name, content, BLOCK)
    assert peer(root, retry + HEARTBEAT * 2, "slow") == prepared
    assert peer(root, retry + V["checkpoint"], "slow") == prepared + error(1)
    assert journal.read_bytes() == saved
    last = frame(7, struct.pack("<Q", len(content)))
    assert peer(root, retry + HEARTBEAT * 2 + chunks(DATA), "slow") == prepared + last
    assert peer(root, retry + HEARTBEAT + finish(content), "reset") == (
        ready(name, content, len(content)))
    assert peer(root, retry, "lost_heartbeat") == b""
    assert peer(root, retry, "slow") == HEARTBEAT * 8 + complete(name)
    assert peer(root, retry, "slow") == complete(name)

    get = request(4, name, content)
    assert peer(root, get, "lost_heartbeat") == b""
    response = HEARTBEAT * 8 + ready(name, content) + chunks(DATA)
    assert peer(root, get + HEARTBEAT, "slow") == response + error(1)
    assert peer(root, get + V["checkpoint"] + last + complete(name), "slow") == (
        response + chunks(DATA) + finish(content))
    resumed = request(4, name, content, split, True)
    assert peer(root, resumed, "slow") == (
        HEARTBEAT * 8 + ready(name, content, split) + chunks(DATA[split:]))


def test_heartbeat_validation(root):
    name = "upload"
    put = request(3, name, DATA)
    expected = ready(name, DATA)
    assert peer(root, HEARTBEAT) == error(1)
    for invalid in (frame(7), frame(7, bytes(7)), frame(7, bytes(9)), V["checkpoint"]):
        assert peer(root, put + HEARTBEAT + invalid) == expected + error(1)
    assert peer(root, put + chunks(b"x") + HEARTBEAT) == expected + error(1)
    assert peer(root, put + chunks(DATA) + HEARTBEAT) == expected + V["checkpoint"] + error(1)
    part = next((root / "MTXFER").glob("*.part"))
    # EOF on the fifteenth read gives no progress to report.
    with part.open("r+b") as stream:
        stream.truncate(14 * 4096)
    assert peer(root, put, "slow") == error(8)


def test_commit(root):
    name = "same.txt"
    (root / name).write_bytes(b"old")
    message = request(3, name, b"abc") + V["data"] + V["finish"]
    actual = "same (2).txt"
    assert peer(root, message, "race") == ready("same (1).txt", b"abc") + complete(actual)
    assert (root / name).read_bytes() == b"old"
    assert (root / "same (1).txt").read_bytes() == b"late"
    assert (root / actual).read_bytes() == b"abc"
    assert peer(root, cancel(name)) == complete(actual)
    zero = request(3, "zero", b"", identity=bytes(16))
    assert peer(root, zero + HEARTBEAT * 2 + finish(b""), "reset") == ready("zero", b"")
    assert peer(root, zero, "slow") == complete("zero")
    assert peer(root, request(4, "zero", b"") + complete("zero"), "slow") == (
        ready("zero", b"") + finish(b""))
    assert not list((root / "MTXFER").glob("*.part"))
    name = ".hidden"
    start = request(3, name, b"abc", identity=b"x" * 16)
    message = start + V["data"] + V["finish"]
    assert peer(root, message, "before_rename") == ready(name, b"abc")
    (root / name).write_bytes(b"existing")
    assert peer(root, start + V["finish"]) == (
        ready(".hidden (1)", b"abc", 3) + complete(".hidden (1)"))
    assert (root / name).read_bytes() == b"existing"


def test_long_names(root):
    for name in ("a." + "x" * 253, "📁文." + "x" * 247):
        (root / name).write_bytes(b"keep")
        assert peer(root, request(3, name, b"abc")) == error(10)
        assert (root / name).read_bytes() == b"keep"
    assert not list((root / "MTXFER").iterdir())

    name = "测" * 85
    actual = "测" * 83 + " (1)"
    (root / name).write_bytes(b"keep")
    start = request(3, name, b"abc", identity=b"x" * 16)
    assert peer(root, start + V["data"] + V["finish"]) == ready(actual, b"abc") + complete(actual)
    assert (root / name).read_bytes() == b"keep"
    assert (root / actual).read_bytes() == b"abc"

    folder = "文档.v1"
    (root / folder).mkdir()
    stem = "新 年" + "测" * 80
    leaf = stem + "📁.txt"
    assert len(leaf.encode()) == 255
    name = f"{folder}/{leaf}"
    original = request(3, name, b"keep", identity=bytes(16))
    assert peer(root, original + chunks(b"keep") + finish(b"keep")) == (
        ready(name, b"keep") + complete(name))
    listing = peer(root, frame(1, path(folder) + bytes(17)))
    assert listing[36] == 1 and listing[53:] == path(leaf)

    # A late (9) forces (10) to cut inside the last three-byte character.
    for n in range(1, 9):
        (root / folder / f"{stem} ({n}).txt").write_bytes(b"old")
    proposed = f"{folder}/{stem} (9).txt"
    actual = f"{folder}/{stem[:-1]} (10).txt"
    start = request(3, name, b"abc")
    assert peer(root, start + V["data"] + V["finish"], "race") == (
        ready(proposed, b"abc") + complete(actual))
    assert (root / name).read_bytes() == b"keep"
    assert (root / proposed).read_bytes() == b"late"
    assert (root / actual).read_bytes() == b"abc"
    (root / proposed).unlink()
    assert peer(root, start, "replay") == complete(actual)
    assert peer(root, cancel(name)) == complete(actual)
    assert peer(root, request(4, actual, b"abc") + complete(actual)) == (
        ready(actual, b"abc") + V["data"] + V["finish"])
    for alias in (actual + " ", actual + "."):
        assert peer(root, request(3, alias, b"abc")) == error(1)
        assert peer(root, request(4, alias, b"abc")) == error(1)


def test_path_budget(directory):
    # Leave eleven bytes for the leaf in a 1024-byte absolute path including NUL.
    root = directory / "card"
    parent = ("d" * 250 + "/") * 3
    parent += "p" * (1023 - len(os.fsencode(root)) - len(parent) - 2 - 11)
    (root / parent).mkdir(parents=True)
    too_short = f"{parent}/📁文.txt"
    (root / too_short).write_bytes(b"old")
    assert peer(root, request(3, too_short, b"abc")) == error(10)
    assert (root / too_short).read_bytes() == b"old"

    name = f"{parent}/测文a.txt"
    actual = f"{parent}/测 (1).txt"
    (root / name).write_bytes(b"keep")
    start = request(3, name, b"abc")
    assert peer(root, start + V["data"] + V["finish"], "reset") == ready(actual, b"abc")
    assert (root / name).read_bytes() == b"keep"
    assert (root / actual).read_bytes() == b"abc"
    remounted = root.rename(directory / "v")
    assert peer(remounted, start) == complete(actual)
    assert peer(remounted, start, "replay") == complete(actual)
    longer = remounted.rename(directory / "volume")
    assert peer(longer, cancel(name)) == complete(actual)


def test_retry(root):
    name = "partial"
    content = DATA + b"!"
    start = request(3, name, content)
    retry = request(3, name, content, resume=True)
    assert peer(root, retry, "full") == error(6)
    assert peer(root, retry, "recording") == error(3)
    assert peer(root, retry, "lost_ready") == b""
    assert peer(root, retry, "suspend") == ready(name, content)
    assert peer(root, retry + V["data"], "fault") == ready(name, content) + V["error_stale"]
    assert peer(root, retry + frame(6), log=("put", 0, 1)) == ready(name, content) + error(1)
    assert peer(root, start + chunks(DATA[:-1]) + frame(6, b"ab")) == ready(name, content) + error(1)
    assert peer(root, start + chunks(DATA), "sync_failure") == ready(name, content) + error(6)
    assert peer(root, retry) == ready(name, content)
    assert peer(root, retry + chunks(DATA)) == ready(name, content) + V["checkpoint"]
    assert peer(root, retry) == ready(name, content, BLOCK)
    journal = next((root / "MTXFER").glob("*.meta"))
    with journal.open("r+b") as stream:
        stream.write(b"torn")
    assert peer(root, retry) == ready(name, content)
    assert peer(root, retry + chunks(DATA)) == ready(name, content) + V["checkpoint"]
    part = next((root / "MTXFER").glob("*.part"))
    with part.open("r+b") as stream:
        stream.write(b"damaged")
    assert peer(root, retry) == error(8)
    assert peer(root, cancel(name)) == V["cancel_response"]
    assert not part.exists() and not journal.exists()
    assert peer(root, cancel(name)) == V["cancel_response"]
    assert peer(root, start + finish(content)) == ready(name, content) + error(8)
    assert peer(root, cancel(name)) == V["cancel_response"]
    small = request(3, name, b"abc")
    assert peer(root, small + chunks(b"xyz") + finish(b"abc")) == ready(name, b"abc") + error(8)
    assert peer(root, small + chunks(b"abc") + finish(b"xyz")) == ready(name, b"abc") + error(8)
    assert peer(root, small + chunks(b"abc") + finish(b"abc"), log=("put", 3, 0)) == (
        ready(name, b"abc") + complete(name))


def test_paths(root):
    empty = V["list_response"][:-1] + b"\x00"
    assert peer(root, V["list_root"]) == empty
    (root / "MTXFER").mkdir()
    (root / "MTXFER/private").write_bytes(b"private")
    assert peer(root, V["list_root"]) == empty
    (root / "alias").symlink_to(root / "MTXFER")
    for bad in ("", "/sdcard/test", "../x", "a//b", "a/./x", "a/", ". ", "a./x", "x ",
                "0:/a", "a\\b", "a\0b", "a?b", "a\nb", "mtxfer", "MtXfEr/private",
                b"\xc0\xaf", b"\xed\xa0\x80", b"\xf4\x90\x80\x80", b"\xe2\x82",
                "alias/private"):
        assert peer(root, frame(2, path(bad))) == error(1), bad
        assert peer(root, request(3, bad, b"")) == error(1), bad
    assert peer(root, frame(2, path("a" * 256))) == error(10)
    assert peer(root, frame(2, path("a") + b"x")) == error(1)
    body = V["put"][3:]
    assert peer(root, frame(3, body + b"x")) == error(1)
    assert peer(root, frame(3, body[:-1])) == error(1)
    assert peer(root, frame(3, body[:-81] + b"\x02" + body[-80:])) == error(1)
    assert peer(root, frame(3, body[:-80] + bytes([255]) * 8 + body[-72:])) == error(10)
    assert peer(root, frame(4, body)) == error(1)
    assert peer(root, request(3, "a", b"abc", 1)) == error(1)
    assert peer(root, request(3, "a", b"abc", 4, True)) == error(1)
    assert peer(root, request(3, "a", b"x", epoch=(2, 4))) == V["error_stale"]
    assert peer(root, request(3, "missing/a", b"x")) == error(5)
    assert peer(root, request(4, "mtxfer/private", b"private")) == error(1)
    assert peer(root, frame(1, path("") + bytes(16) + b"\x03")) == error(1)
    assert peer(root, V["list_root"], "oom") == error(12)
    assert peer(root, V["list_root"], "suspended") == error(3)
    (root / "alias").unlink()
    invalid = root / os.fsdecode(b"bad\xff")
    invalid.touch()
    (root / "valid").touch()
    listing = peer(root, V["list_root"])
    assert listing[36] == 1 and listing[53:] == path("valid")
    invalid.unlink()
    (root / "valid").unlink()
    for i in range(18):
        (root / str(i)).mkdir()
    for i in range(16):
        (root / f"{i}.txt").touch()
    first = peer(root, V["list_root"])
    assert first[19] == 1 and first[36] == 16
    next_page = frame(1, path("") + first[3:20])
    assert peer(root, next_page, "remount") == V["error_stale"]
    second = peer(root, next_page)
    assert second[19] == 2 and second[36] == 16
    third = peer(root, frame(1, path("") + second[3:20]))
    assert third[19] == 0 and third[36] == 2
    assert peer(root, frame(1, path("") + bytes(8) + first[11:20])) == V["error_stale"]


def test_wallpaper_vectors(root):
    (root / "DCIM").mkdir()
    image = root / "DCIM" / "测.jpg"
    image.write_bytes(b"abc")
    kept = root / "DCIM" / "keep.txt"
    kept.write_bytes(b"keep")
    assert peer(root, V["wallpaper_info_request"]) == V["wallpaper_info_response"]
    for _ in range(2):
        assert peer(root, V["wallpaper_prepare_request"]) == V["wallpaper_prepare_response"]
        assert peer(root, V["wallpaper_apply_request"]) == V["wallpaper_apply_response"]
        assert peer(root, V["wallpaper_reset_request"]) == V["wallpaper_reset_response"]
    assert image.read_bytes() == b"abc" and kept.read_bytes() == b"keep"


def test_wallpaper_storage(root):
    fresh = root / "fresh"
    fresh.mkdir()
    created = frame(13, struct.pack("<II", 2, 6))
    assert peer(fresh, V["wallpaper_prepare_request"]) == created
    assert (fresh / "DCIM").is_dir()
    for mode in ("no_card", "before_mount"):
        empty = root / mode
        empty.mkdir()
        assert peer(empty, V["wallpaper_info_request"], mode) == wallpaper_info(0), mode
        assert peer(empty, V["wallpaper_reset_request"], mode) == V["wallpaper_reset_response"], mode
        assert peer(empty, V["wallpaper_prepare_request"], mode) == error(2), mode
        assert peer(empty, V["wallpaper_apply_request"], mode) == error(2), mode
        assert not any(empty.iterdir()), mode


def test_wallpaper_rejections(root):
    (root / "DCIM").mkdir()
    image = root / "DCIM" / "测.jpg"
    image.write_bytes(b"abc")
    valid = V["wallpaper_apply_request"]
    for name in ("", "测.jpg", "DCIM", "DCIM/", "DCIM//测.jpg", "DCIM/sub/测.jpg",
                 "DCIM/../测.jpg", "/DCIM/测.jpg", "dcim/测.jpg", "DCIM\\测.jpg",
                 "DCIM/测.jpg ", "DCIM/测.jpg/"):
        assert peer(root, wallpaper_apply(name, b"abc")) == error(1), name
    payload = path("DCIM/测.jpg") + struct.pack("<Q", 3) + digest(b"abc")
    assert peer(root, frame(14, payload + b"x")) == error(1)
    assert peer(root, frame(14, payload[:-1])) == error(1)
    for op in (12, 13, 15):
        assert peer(root, frame(op, b"x")) == error(1)
    assert peer(root, wallpaper_apply("DCIM/missing.jpg", b"abc")) == error(5)
    assert peer(root, wallpaper_apply("DCIM/测.jpg", b"abc", 4)) == error(4)
    assert peer(root, wallpaper_apply("DCIM/测.jpg", b"abc", 3, digest(b"xyz"))) == error(8)
    big = root / "DCIM" / "big.jpg"
    with big.open("wb") as stream:
        stream.truncate(4 * 1024 * 1024 + 1)
    huge = frame(14, path("DCIM/big.jpg") + struct.pack("<Q", 4 * 1024 * 1024 + 1)
                 + digest(b"abc"))
    assert peer(root, huge) == error(10)
    assert peer(root, valid, "busy") == error(3)
    assert peer(root, V["wallpaper_reset_request"], "busy") == error(3)
    assert image.read_bytes() == b"abc"


if __name__ == "__main__":
    cache = ROOT / ".cache"
    cache.mkdir(exist_ok=True)
    for test in (test_storage, test_vectors, test_resume, test_pause, test_preparation,
                 test_heartbeat_validation, test_commit, test_long_names, test_path_budget,
                 test_retry, test_paths, test_wallpaper_vectors, test_wallpaper_storage,
                 test_wallpaper_rejections):
        with tempfile.TemporaryDirectory(dir=cache) as directory:
            test(Path(directory))
