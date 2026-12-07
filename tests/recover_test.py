#!/usr/bin/env python3
"""FolixRecover end-to-end check on throwaway disk images (macOS, no admin rights needed).

    cmake --build build --target tst_recover
    # or: python3 tests/recover_test.py build/FolixRecover

For FAT32, exFAT and FAT16 it makes a disk image under /private/tmp, copies files of known content
onto it, deletes some (also a whole folder tree), scans the image's /dev/rdiskN with FolixRecover,
restores what was found and compares every restored file with the original byte for byte.
The images are detached and deleted at the end. Nothing else is written to any disk device.
"""

import filecmp
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile

HELPER = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "build/FolixRecover")

# name -> size; paths are relative to the volume root
KEEP = {"keep.bin": 500_000, "Оставить/note.txt": 1234}
DELETE = {
    "small.txt": 100,
    "a.bin": 100_000,                                  # 8.3 name: its first letter is lost on delete
    "medium.bin": 5000,
    "Очень длинное имя файла — проверка LFN.jpg": 300_000,
    "big.dat": 3_300_000,
    "empty.txt": 0,
    "Папка/inner.bin": 200_000,                        # the whole "Папка" tree is deleted
    "Папка/Вложенная/deep.txt": 7777,
    "Оставить/gone.bin": 64_000,                       # deleted from a folder that stays
}
FILESYSTEMS = [("MS-DOS FAT32", "64m"), ("ExFAT", "64m"), ("MS-DOS FAT16", "32m")]


def run(*args, **kw):
    return subprocess.run(list(args), check=True, capture_output=True, **kw)


def helper(*args):
    out = subprocess.run([HELPER, *args], capture_output=True, text=True)
    return [json.loads(line) for line in out.stdout.splitlines() if line.strip()]


def attach(image):
    p = plistlib.loads(run("hdiutil", "attach", "-plist", "-nobrowse", image).stdout)
    whole, part, mount = None, None, None
    for e in p["system-entities"]:
        if e.get("mount-point"):
            part, mount = e["dev-entry"], e["mount-point"]
        else:
            whole = e["dev-entry"]
    return whole or part, part, mount


def check(fs, size, work, origs):
    image = os.path.join(work, fs.replace(" ", "_") + ".dmg")
    run("hdiutil", "create", "-size", size, "-fs", fs, "-volname", "FXREC", image)
    whole, part, mount = attach(image)
    ok = 0
    problems = []
    try:
        for rel in list(KEEP) + list(DELETE):
            dst = os.path.join(mount, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            run("cp", "-X", os.path.join(origs, rel), dst)
        run("sync")
        for rel in DELETE:
            os.remove(os.path.join(mount, rel))
        shutil.rmtree(os.path.join(mount, "Папка"))
        run("sync")

        rdev = part.replace("/dev/disk", "/dev/rdisk")
        lines = helper("scan", rdev)
        info = next(l for l in lines if l["type"] == "info")
        found = [l for l in lines if l["type"] == "file" and not l["name"].startswith("._")]
        by_path = {(f["dir"].rstrip("/") + "/" + f["name"]).lstrip("/"): f for f in found}
        listed_kept = [k for k in KEEP if k in by_path]
        if listed_kept:
            problems.append("kept files listed as deleted: %s" % listed_kept)

        spec = os.path.join(work, "spec.txt")
        with open(spec, "w", encoding="utf-8") as f:
            for rel in DELETE:
                d = by_path.get(rel)
                if not d:
                    problems.append("not found: " + rel)
                    continue
                if d["quality"] != 0:
                    problems.append("quality %d for %s" % (d["quality"], rel))
                f.write("%d\t%d\t%d\t%d\t%s\n" % (d["cluster"], d["size"], 1 if d["chain"] else 0, d["mtime"], rel))

        # Restoring onto the scanned disk itself must be refused.
        same = helper("restore", rdev, spec, mount)
        if not any(l["type"] == "error" and l["code"] == "samedisk" for l in same):
            problems.append("restore onto the same disk was not refused")

        out = os.path.join(work, "out-" + fs.replace(" ", "_"))
        os.makedirs(out)
        res = helper("restore", rdev, spec, out)
        done = next((l for l in res if l["type"] == "done"), None)
        if not done or done["failed"]:
            problems.append("restore result: %s" % done)
        for rel in DELETE:
            got = os.path.join(out, rel)
            if os.path.isfile(got) and filecmp.cmp(got, os.path.join(origs, rel), shallow=False):
                ok += 1
            else:
                problems.append("differs or missing after restore: " + rel)
        print("%-13s %s: %d of %d deleted files restored byte-identical (cluster %d B)"
              % (fs, info["fs"], ok, len(DELETE), info["clusterSize"]))

        # Fill most of the free space: what was deleted gets overwritten, and the scan must say so.
        free = shutil.disk_usage(mount).free
        with open(os.path.join(mount, "filler.bin"), "wb") as f:
            left = max(0, free - 600_000)
            while left > 0:
                n = min(left, 1 << 20)
                f.write(b"\0" * n)
                left -= n
        run("sync")
        found = [l for l in helper("scan", rdev) if l["type"] == "file" and not l["name"].startswith("._")]
        flagged = [f for f in found if f["quality"] != 0]
        good = [f for f in found if f["quality"] == 0 and f["size"] > 0]
        spec2 = os.path.join(work, "spec2.txt")
        with open(spec2, "w", encoding="utf-8") as f:
            for d in good:
                rel = (d["dir"].rstrip("/") + "/" + d["name"]).lstrip("/")
                f.write("%d\t%d\t%d\t%d\t%s\n" % (d["cluster"], d["size"], 1 if d["chain"] else 0, d["mtime"], rel))
        out2 = os.path.join(work, "out2-" + fs.replace(" ", "_"))
        os.makedirs(out2)
        helper("restore", rdev, spec2, out2)
        for d in good:
            rel = (d["dir"].rstrip("/") + "/" + d["name"]).lstrip("/")
            if rel in DELETE and not filecmp.cmp(os.path.join(out2, rel), os.path.join(origs, rel), shallow=False):
                problems.append("marked good after overwrite but differs: " + rel)
        if not flagged:
            problems.append("nothing marked as overwritten after filling the disk")
        print("%-13s after filling the disk: %d marked overwritten, %d still good and identical"
              % ("", len(flagged), len(good)))
    finally:
        run("hdiutil", "detach", whole)
        os.remove(image)
    return problems


def main():
    if not os.access(HELPER, os.X_OK):
        sys.exit("no helper at " + HELPER)
    work = tempfile.mkdtemp(prefix="folix-recover-", dir="/private/tmp")
    try:
        origs = os.path.join(work, "orig")
        for rel, size in {**KEEP, **DELETE}.items():
            p = os.path.join(origs, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "wb") as f:
                f.write(os.urandom(size))
        problems = []
        for fs, size in FILESYSTEMS:
            problems += ["%s: %s" % (fs, p) for p in check(fs, size, work, origs)]
    finally:
        shutil.rmtree(work, ignore_errors=True)
    if problems:
        print("FAILED:\n  " + "\n  ".join(problems))
        sys.exit(1)
    print("OK")


if __name__ == "__main__":
    main()
