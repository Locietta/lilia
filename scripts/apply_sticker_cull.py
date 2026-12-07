"""Remove the stickers marked on the cull page from lilia's pool.

    python3 scripts/apply_sticker_cull.py cull.json [--data-dir ~/.local/share/lilia] [--dry-run]

Reads the "delete" map of a cull.json exported by scripts/sticker_cull_page.py
({"<id>": "<reason>"}) and marks those registered stickers rejected by the
user (modified_by = 'USER'), as lilia's own rejection does: the row stays so
the sticker is never learned again, its usage snippets go, and its file moves
to the backup directory instead of being deleted. The database is backed up
first. lilia reads the pool on every search, so it needs no restart. Prints
counts only.
"""

import argparse
import collections
import contextlib
import json
import os
import shutil
import sqlite3
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("cull")
    parser.add_argument("--data-dir", default="~/.local/share/lilia")
    parser.add_argument("--backup-dir", default="~/backups/lilia")
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()
    with open(args.cull, encoding="utf-8") as file:
        marked = json.load(file).get("delete") or {}
    data = os.path.expanduser(args.data_dir)
    with contextlib.closing(sqlite3.connect(os.path.join(data, "lilia.db"))) as db:
        db.execute("PRAGMA busy_timeout = 5000")
        registered = dict(
            db.execute("SELECT id, path FROM stickers WHERE status = 'registered'")
        )
        todo = [
            (int(key), reason)
            for key, reason in marked.items()
            if int(key) in registered
        ]
        reasons = collections.Counter(reason for _, reason in todo)
        print(
            f"{len(todo)} to remove ({dict(reasons)}), {len(marked) - len(todo)} no longer registered"
        )
        if not todo or args.dry_run:
            return

        stamp = time.strftime("%Y%m%d-%H%M%S")
        backups = os.path.expanduser(args.backup_dir)
        os.makedirs(backups, mode=0o700, exist_ok=True)
        backup = os.path.join(backups, f"lilia.db-{stamp}-before-cull")
        if os.name == "posix":
            os.close(os.open(backup, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600))
        with contextlib.closing(sqlite3.connect(backup)) as copy:
            db.backup(copy)
        if os.name == "posix":
            os.chmod(backup, 0o600)
        print(f"backup: {backup}")

        with db:
            for sticker_id, _ in todo:
                db.execute(
                    "UPDATE stickers SET status = 'rejected', modified_by = 'USER' WHERE id = ?",
                    (sticker_id,),
                )
                db.execute(
                    "DELETE FROM sticker_evidence WHERE sticker_id = ?", (sticker_id,)
                )
                db.execute(
                    "DELETE FROM sticker_evidence_boundaries WHERE sticker_id = ?",
                    (sticker_id,),
                )
    files = os.path.join(backups, f"stickers-culled-{stamp}")
    os.makedirs(files, mode=0o700, exist_ok=True)
    moved = 0
    for sticker_id, _ in todo:
        source = os.path.join(data, registered[sticker_id])
        if os.path.exists(source):
            shutil.move(source, os.path.join(files, os.path.basename(source)))
            moved += 1
    print(f"removed {len(todo)} stickers; {moved} files moved to {files}")


if __name__ == "__main__":
    main()
