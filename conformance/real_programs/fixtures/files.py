"""File I/O through WASI: create, append, seek, rename, list, stat, remove."""
import os

base = "/work/pyfiles"
os.mkdir(base)
with open(base + "/a.bin", "wb") as f:
    f.write(bytes(range(256)) * 64)
with open(base + "/a.bin", "ab") as f:
    f.write(b"tail\r\n")
with open(base + "/a.bin", "r+b") as f:
    f.seek(100)
    f.write(b"PATCH")
    f.seek(-6, os.SEEK_END)
    print("tail:", f.read())
    f.seek(98)
    print("patched:", f.read(9))
print("size:", os.path.getsize(base + "/a.bin"))
os.rename(base + "/a.bin", base + "/b.bin")
with open(base + "/text.txt", "w", encoding="utf-8", newline="") as f:
    f.write("line one\nline two\r\nhéllo 世界\n")
print("listing:", sorted(os.listdir(base)))
print("isdir:", os.path.isdir(base), "isfile:", os.path.isfile(base + "/b.bin"))
with open(base + "/text.txt", "rb") as f:
    print("raw:", f.read())
try:
    open(base + "/missing.txt")
except OSError as e:
    print("missing:", type(e).__name__, e.errno)
try:
    open("/work/../../etc/passwd")
except OSError as e:
    print("escape:", type(e).__name__)
os.mkdir(base + "/sub")
os.rmdir(base + "/sub")
os.remove(base + "/text.txt")
print("final:", sorted(os.listdir(base)))
