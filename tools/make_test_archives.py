#!/usr/bin/env python3
"""Makes tests/archives on Windows with the installed WinRAR and 7-Zip: every format, with and without a
password, whole and in parts, plus damaged and incomplete ones. Not kept in the repository."""
import gzip
import os
import random
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "tests" / "archives"
RAR = r"C:\Program Files\WinRAR\Rar.exe"
ZIP7 = r"C:\Program Files\7-Zip\7z.exe"
PW = "Senha123"
LIST = []


def sh(*a, cwd):
    r = subprocess.run([str(x) for x in a], cwd=cwd, capture_output=True, text=True, errors="replace")
    if r.returncode:
        sys.exit(f"{a}: {r.stdout[-400:]} {r.stderr[-400:]}")


def want(name, pw, code="ok", extra=""):
    LIST.append(f"{name} {pw} {code} {extra}".strip())


def main():
    shutil.rmtree(OUT, ignore_errors=True)
    plain = OUT / "plain"
    (plain / "sub" / "pasta com espaço").mkdir(parents=True)
    rnd = random.Random(7)
    (plain / "big.bin").write_bytes(b"".join(rnd.randbytes(3000) + b"texto repetido " * 300 for _ in range(400)))
    (plain / "text.txt").write_text("linha de texto\n" * 20000, encoding="utf-8", newline="\n")
    (plain / "sub" / "ação.txt").write_text("acentos: ção ã é\n", encoding="utf-8", newline="\n")
    (plain / "sub" / "pasta com espaço" / "stored.bin").write_bytes(rnd.randbytes(100003))
    (plain / "sub" / "empty.txt").write_bytes(b"")
    exe = Path(ZIP7).read_bytes()
    (plain / "prog.exe").write_bytes(exe)
    items = [p.name for p in plain.iterdir()]

    def rar(name, *opt, first=None, pw=None):
        sh(RAR, "a", "-idq", "-r", *opt, *([pw] if pw else []), OUT / name, *items, cwd=plain)
        return first or name

    hp, p = f"-hp{PW}", f"-p{PW}"
    for label, opts in (("", []), ("-solid", ["-s"]), ("-store", ["-m0"]), ("-blake", ["-htb"])):
        want(rar(f"r5{label}.rar", *opts), "-")
        n = rar(f"r5{label}-p.rar", *opts, pw=p)
        want(n, PW), want(n, "-", "need_password"), want(n, "errada", "wrong_password")
        n = rar(f"r5{label}-hp.rar", *opts, pw=hp)
        want(n, PW), want(n, "-", "need_password"), want(n, "errada", "wrong_password")
        rar(f"r5{label}-vol.rar", "-v300k", *opts)
        want(f"r5{label}-vol.part01.rar" if (OUT / f"r5{label}-vol.part01.rar").exists() else f"r5{label}-vol.part1.rar", "-")
        for kind, pw in (("p", p), ("hp", hp)):
            rar(f"r5{label}-vol-{kind}.rar", "-v300k", *opts, pw=pw)
            parts = sorted(OUT.glob(f"r5{label}-vol-{kind}.part*.rar"))
            want(parts[0].name, PW), want(parts[2].name, PW), want(parts[0].name, "errada", "wrong_password")
    want(rar("r5-dict.rar", "-md128m"), "-")
    want(rar("r5-rr.rar", "-rr5"), "-")

    def z7(name, *opt):
        sh(ZIP7, "a", "-bso0", "-bsp0", *opt, OUT / name, *items, cwd=plain)
        return name

    for label, opts in (("", []), ("-copy", ["-mx0"]), ("-ppmd", ["-m0=PPMd"]), ("-lzma1", ["-m0=LZMA"]), ("-nonsolid", ["-ms=off"]),
                        ("-bcj2", ["-mf=BCJ2"])):
        want(z7(f"z{label}.7z", *opts), "-")
        n = z7(f"z{label}-p.7z", *opts, p)
        want(n, PW), want(n, "-", "need_password")
        n = z7(f"z{label}-hp.7z", *opts, p, "-mhe=on")
        want(n, PW), want(n, "-", "need_password"), want(n, "errada", "wrong_password")
    want("z-p.7z", "errada", "damaged")
    z7("z-vol.7z", "-v300k")
    want("z-vol.7z.001", "-"), want("z-vol.7z.003", "-")
    z7("z-vol-hp.7z", "-v300k", p, "-mhe=on")
    want("z-vol-hp.7z.001", PW)

    for label, opts in (("", []), ("-store", ["-mx0"]), ("-deflate64", ["-mm=Deflate64"]), ("-lzma", ["-mm=LZMA"])):
        if label != "-deflate64":
            want(z7(f"k{label}.zip", "-tzip", *opts), "-")
        for enc in ("AES256", "ZipCrypto"):
            if label == "-deflate64" or (label == "-lzma" and enc == "ZipCrypto"):
                continue
            n = z7(f"k{label}-{enc}.zip", "-tzip", *opts, p, f"-mem={enc}")
            want(n, PW), want(n, "-", "need_password")
            if enc == "AES256":
                want(n, "errada", "wrong_password")
    z7("k-vol.zip", "-tzip", "-v300k")
    want("k-vol.zip.001", "-")
    z7("k-vol-p.zip", "-tzip", "-v300k", p, "-mem=AES256")
    want("k-vol-p.zip.002", PW)

    # .z01 parts, as a spanned zip stores them: split a zip and rewrite disk numbers and places
    span("k.zip", "span")
    want("span.zip", "-"), want("span.z01", "-")
    span("k-AES256.zip", "spanp")
    want("spanp.zip", PW)

    # tar, plain and packed, as `tar -C plain .` makes it, with a link that is left out
    def tar(name, mode):
        with tarfile.open(OUT / name, mode) as t:
            link = tarfile.TarInfo("./link")
            link.type, link.linkname = tarfile.SYMTYPE, "/etc/passwd"
            t.add(plain, "./")
            t.addfile(link)
        return name

    for name, mode in (("t.tar", "w"), ("t.tar.gz", "w:gz"), ("t.tgz", "w:gz"), ("t.tar.xz", "w:xz"), ("t.txz", "w:xz")):
        want(tar(name, mode), "-")
    gz = (OUT / "t.tar.gz").read_bytes()
    for i in range(0, len(gz), 300 * 1024):
        (OUT / f"tv.tar.gz.{i // (300 * 1024) + 1:03d}").write_bytes(gz[i:i + 300 * 1024])
    want("tv.tar.gz.001", "-")
    # one that says it is right but whose checksum at the end is not, and two cut ones
    (OUT / "bad-t.tar.gz").write_bytes(gz[:-8] + bytes(4) + gz[-4:])
    (OUT / "cut-t.tar.gz").write_bytes(gz[:len(gz) * 2 // 3])
    (OUT / "cut-t.tar.xz").write_bytes((OUT / "t.tar.xz").read_bytes()[:-2000])
    (OUT / "nottar.gz").write_bytes(gzip.compress(b"only some text, not a tar\n" * 100))
    want("bad-t.tar.gz", "-", "damaged"), want("cut-t.tar.gz", "-", "damaged"), want("cut-t.tar.xz", "-", "damaged")
    want("nottar.gz", "-", "damaged")
    with tarfile.open(OUT / "evil.tar", "w") as t:
        t.addfile(tarfile.TarInfo("../../escaped.txt"))
    want("evil.tar", "-", "unsafe")

    # old names: .rar .r00 .r01
    for i, q in enumerate(sorted(OUT.glob("r5-vol-p.part*.rar"))):
        shutil.copy(q, OUT / ("old.rar" if i == 0 else f"old.r{i - 1:02d}"))
    want("old.rar", PW), want("old.r01", PW)

    # incomplete and damaged
    parts = sorted(OUT.glob("r5-vol.part*.rar"))
    w = len(parts[0].name) - len("r5-vol.part.rar")
    for q in parts:
        if q != parts[1]:
            shutil.copy(q, OUT / q.name.replace("r5-vol", "gap"))
        if q != parts[-1]:
            shutil.copy(q, OUT / q.name.replace("r5-vol", "cut"))
    want(f"gap.part{1:0{w}d}.rar", "-", "missing"), want(f"cut.part{1:0{w}d}.rar", "-", "missing")
    for i, q in enumerate(sorted(OUT.glob("z-vol.7z.*"))):
        if i < 3:
            shutil.copy(q, OUT / q.name.replace("z-vol", "cutz"))
    want("cutz.7z.001", "-", "missing")
    for src in ("r5.rar", "r5-p.rar", "z.7z", "k.zip", "r5-blake-p.rar", "k-AES256.zip", "r5-store-p.rar", "z-copy-p.7z", "k-store.zip"):
        b = bytearray((OUT / src).read_bytes())
        for k in range(200):
            b[len(b) // 2 + k] ^= 0x55
        (OUT / f"bad-{src}").write_bytes(b)
        want(f"bad-{src}", PW if "-p" in src or "AES" in src else "-", "damaged")
    import zipfile
    with zipfile.ZipFile(OUT / "evil.zip", "w") as z:
        z.writestr("../../escaped.txt", "x")
    want("evil.zip", "-", "unsafe")
    (OUT / "notes.txt").write_text("nao sou um arquivo compactado, so texto mesmo\n")
    want("notes.txt", "-", "damaged")

    # RAR4, which WinRAR no longer makes: the ones libarchive tests with
    import binascii
    uu = ROOT / "third_party/libarchive-3.8.11/libarchive/test"
    for f in sorted(uu.glob("test_read_format_rar4_*encrypted*.rar.uu")) + sorted(uu.glob("test_read_format_rar5_*encrypted*.rar.uu")):
        data = b"".join(binascii.a2b_uu(x) for x in f.read_text().splitlines()[1:] if x and x not in ("`", "end"))
        (OUT / f.name[17:-3]).write_bytes(data)
        # Those that need one password only (it is in libarchive's test)
        if "filenames" in f.name or "solid" in f.name:
            # libarchive does not read solid RAR4 at all
            want(f.name[17:-3], "password", "unsupported" if "rar4_solid" in f.name else "ok", "-"), want(f.name[17:-3], "-", "need_password")
    (OUT / "list.txt").write_text("\n".join(LIST) + "\n", encoding="utf-8", newline="\n")
    print(len(LIST), "cases,", sum(x.stat().st_size for x in OUT.rglob("*") if x.is_file()) // 1048576, "MB")


def span(src, stem, size=300 * 1024):
    """A spanned zip: the data cut in parts, the index telling part and place inside it"""
    b = (OUT / src).read_bytes()
    e = b.rfind(b"PK\5\6")
    n, size_cd, off = (int.from_bytes(b[e + i:e + i + k], "little") for i, k in ((10, 2), (12, 4), (16, 4)))
    data, cd = b"PK\x07\x08" + b[:off], bytearray(b[off:off + size_cd])
    p = 0
    while p < len(cd):
        loc = int.from_bytes(cd[p + 42:p + 46], "little") + 4
        cd[p + 34:p + 36] = (loc // size).to_bytes(2, "little")
        cd[p + 42:p + 46] = (loc % size).to_bytes(4, "little")
        p += 46 + sum(int.from_bytes(cd[p + i:p + i + 2], "little") for i in (28, 30, 32))
    parts = [data[i:i + size] for i in range(0, len(data), size)]
    last = len(parts) - 1
    tail = bytearray(b[e:e + 22])
    for at, v, k in ((4, last, 2), (6, last, 2), (16, len(parts[-1]), 4), (20, 0, 2)):
        tail[at:at + k] = v.to_bytes(k, "little")
    for i, d in enumerate(parts[:-1]):
        (OUT / f"{stem}.z{i + 1:02d}").write_bytes(d)
    (OUT / f"{stem}.zip").write_bytes(parts[-1] + bytes(cd) + bytes(tail))


if __name__ == "__main__":
    os.chdir(ROOT)
    main()
