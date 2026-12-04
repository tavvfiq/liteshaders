# Runs one command while holding a project-wide lock, so parallel agents never run xmake, sync_cs_shaders or
# compile_test over each other in the same tree. Lock = the directory .buildlock (mkdir is atomic); a lock older
# than 30 minutes is treated as stale (its owner died) and taken over.
#
# usage: python -I tools/locked.py xmake -y
#        python -I tools/locked.py python -I tools/sync_cs_shaders.py
import os
import pathlib
import subprocess
import sys
import time

LOCK = pathlib.Path(__file__).resolve().parent.parent / ".buildlock"
STALE_S = 30 * 60
WAIT_S = 40 * 60


def acquire() -> None:
    start = time.time()
    while True:
        try:
            LOCK.mkdir()
            (LOCK / "owner.txt").write_text(f"{os.getpid()} {' '.join(sys.argv[1:])}\n", encoding="utf-8")
            return
        except FileExistsError:
            try:
                if time.time() - LOCK.stat().st_mtime > STALE_S:
                    print("locked.py: breaking stale lock", flush=True)
                    release()
                    continue
            except FileNotFoundError:
                continue
            if time.time() - start > WAIT_S:
                sys.exit("locked.py: gave up waiting for .buildlock")
            time.sleep(3)


def release() -> None:
    for f in LOCK.glob("*"):
        f.unlink(missing_ok=True)
    try:
        LOCK.rmdir()
    except FileNotFoundError:
        pass


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    acquire()
    try:
        sys.exit(subprocess.run(sys.argv[1:], cwd=LOCK.parent).returncode)
    finally:
        release()
