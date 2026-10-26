"""Remove known poisoned self-facts and imported cat-suffix expressions.

Run with --dry-run first. Output contains counts, never conversation text.
Bot identity comes from messages.from_self (or --bot-id); ambiguous identities
require --bot-id. Without self messages the known bot ID is used as a fallback.
Home groups are groups where the bot has spoken, plus any --home-group values.
Other groups are treated as foreign; --foreign-group explicitly restricts that
set. If no home groups are known, expression cleanup requires --foreign-group.
Human-edited expressions and private-chat expressions are preserved.

A unique SQLite backup beside the database is made before any deletion, under
a write reservation. Stop lilia before applying so cached habits and concurrent
learning do not reintroduce deleted entries; restart it afterwards. This is a
targeted one-time cleanup, not a semantic detector or a future learning filter.
"""

import argparse
import os
import re
import sqlite3
import tempfile
import unicodedata
from contextlib import closing
from pathlib import Path

DEFAULT_BOT_ID = 3652486380

# Match the reported claims, not every self-fact or every mention of a topic.
POISONED_FACTS = (
    "她是真人不是角色扮演设定",
    "她不喜欢别人试图改造她",
    "她说话带喵的口癖",
    "她只在这个群说话",
    "她看不到其他群聊的历史记录",
    "她不会调那些接口",
    "她玩的是老白龙卡组",
    "她编程只会一点皮毛",
)
CAT_SUFFIX = re.compile(
    r"[\u3400-\u9fffA-Za-z0-9]喵(?=$|[\s，。！？、…～~!?,.;:：；\"'”“‘’「」『』（）()])"
)


def normalized(text: str) -> str:
    return "".join(
        char
        for char in unicodedata.normalize("NFKC", text)
        if not char.isspace() and not unicodedata.category(char).startswith("P")
    )


def candidates(db, bot_id=None, home_groups=(), foreign_groups=()):
    if bot_id is None:
        identities = {
            row[0]
            for row in db.execute(
                "SELECT DISTINCT sender_id FROM messages WHERE from_self = 1 AND sender_id > 0"
            )
        }
        if len(identities) > 1:
            raise ValueError("multiple self identities; specify --bot-id")
        bot_id = next(iter(identities), DEFAULT_BOT_ID)
    facts = [
        (row_id,)
        for row_id, fact in db.execute(
            "SELECT id, fact FROM person_facts WHERE person_id = ?", (bot_id,)
        )
        if any(normalized(fact).startswith(claim) for claim in POISONED_FACTS)
    ]
    home = set(home_groups) | {
        row[0]
        for row in db.execute(
            "SELECT DISTINCT chat_id FROM messages "
            "WHERE from_self = 1 AND sender_id = ? AND chat_type = 'group'",
            (bot_id,),
        )
    }
    foreign = set(foreign_groups)
    expressions = [
        (row_id,)
        for row_id, group_id, style in db.execute(
            "SELECT id, chat_id, style FROM expressions "
            "WHERE chat_type = 'group' AND modified_by != 'USER'"
        )
        if group_id not in home
        and (group_id in foreign if foreign else bool(home))
        and CAT_SUFFIX.search(style)
    ]
    return facts, expressions, bool(home or foreign)


def sanitize(
    path: Path, *, dry_run=False, bot_id=None, home_groups=(), foreign_groups=()
):
    path = path.expanduser().resolve(strict=True)
    uri = path.as_uri()
    with closing(
        sqlite3.connect(uri + ("?mode=ro" if dry_run else "?mode=rw"), uri=True)
    ) as db:
        db.execute("PRAGMA busy_timeout = 5000")
        db.execute("PRAGMA foreign_keys = ON")
        # Reserve writes before selecting rows, so the backup and deletes see
        # the same state. A separate read connection can back up this state.
        db.execute("BEGIN" if dry_run else "BEGIN IMMEDIATE")
        try:
            facts, expressions, scoped = candidates(
                db, bot_id, home_groups, foreign_groups
            )
            print(
                f"{'Would delete' if dry_run else 'Selected'}: {len(facts)} self-facts, {len(expressions)} expressions"
            )
            if not scoped:
                print(
                    "Expression cleanup skipped: no home groups; specify --foreign-group or --home-group."
                )
            if dry_run or not (facts or expressions):
                db.rollback()
                return
            fd, backup_path = tempfile.mkstemp(
                prefix=path.name + ".sanitize-", suffix=".bak", dir=path.parent
            )
            os.close(fd)
            with (
                closing(sqlite3.connect(uri + "?mode=ro", uri=True)) as source,
                closing(sqlite3.connect(backup_path)) as backup,
            ):
                source.backup(backup)
            print(f"Backup: {backup_path}")
            db.executemany("DELETE FROM person_facts WHERE id = ?", facts)
            db.executemany("DELETE FROM expressions WHERE id = ?", expressions)
            db.commit()
            print(f"Deleted: {len(facts)} self-facts, {len(expressions)} expressions")
        except BaseException:
            db.rollback()
            raise


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--db", type=Path, default=Path("~/.local/share/lilia/lilia.db")
    )
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--bot-id", type=int)
    parser.add_argument("--home-group", type=int, action="append", default=[])
    parser.add_argument("--foreign-group", type=int, action="append", default=[])
    args = parser.parse_args()
    try:
        sanitize(
            args.db,
            dry_run=args.dry_run,
            bot_id=args.bot_id,
            home_groups=args.home_group,
            foreign_groups=args.foreign_group,
        )
    except (OSError, sqlite3.Error, ValueError) as error:
        # SQLite errors from triggers can contain row data; do not echo them.
        parser.exit(
            1,
            f"Cleanup failed ({type(error).__name__}); no deletions committed. Check the path, schema, permissions and bot identity.\n",
        )


if __name__ == "__main__":
    main()
