"""Database cleanup tests use synthetic data and the production SQLite schema."""

import sqlite3
import sys
from contextlib import closing
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
import sanitize_db


@pytest.fixture
def database(tmp_path):
    path = tmp_path / "lilia.db"
    schema = (
        (ROOT / "lilia/store/store.cpp")
        .read_text(encoding="utf-8")
        .split('R"sql(', 1)[1]
        .split(')sql"', 1)[0]
    )
    with closing(sqlite3.connect(path)) as db, db:
        db.executescript(schema)
        db.execute(
            "INSERT INTO messages VALUES (1, 'group', 10, 1, 42, 'bot', 0, '[]', '', 1)"
        )
        facts = [
            "她是真人，不是角色扮演设定",
            "她不喜欢别人试图改造她的性格",
            "她说话带“喵”的口癖",
            "她只在这个群说话",
            "她看不到其他群聊的历史记录",
            "她不会调那些接口",
            "她玩的是“老白龙”卡组",
            "她编程只会一点皮毛",
            "她喜欢音乐",
            "她否认自己是真人，不是角色扮演设定",
        ]
        db.executemany(
            "INSERT INTO person_facts (person_id, fact, quote, chat_type, chat_id, message_id, time) VALUES (42, ?, '', 'group', 10, 1, 0)",
            [(fact,) for fact in facts],
        )
        db.execute(
            "INSERT INTO person_facts VALUES (11, 99, ?, '', 'group', 10, 1, 0)",
            (facts[0],),
        )
        db.executemany(
            "INSERT INTO expressions (chat_type, chat_id, style, situation, first_seen, last_active, modified_by) VALUES (?, ?, ?, '', 0, 0, ?)",
            [
                ("group", 20, "用“美味喵”表达满足", "AI"),
                ("group", 20, "似了喵", "AI"),
                ("group", 20, "气哭了喵！", "AI"),
                ("group", 20, "上班喵", "AI"),
                ("group", 10, "美味喵", "AI"),
                ("group", 20, "下班喵", "USER"),
                ("private", 20, "上班喵", "AI"),
                ("group", 20, "喵星人", "AI"),
                ("group", 20, "正常表达", "AI"),
            ],
        )
    return path


def counts(path):
    with closing(sqlite3.connect(path)) as db:
        return tuple(
            db.execute(f"SELECT count(*) FROM {table}").fetchone()[0]
            for table in ("person_facts", "expressions", "messages")
        )


def test_dry_run_backup_and_idempotence(database, capsys):
    before = database.read_bytes()
    sanitize_db.sanitize(database, dry_run=True)
    assert database.read_bytes() == before
    assert not list(database.parent.glob("*.bak"))
    assert "8 self-facts, 4 expressions" in capsys.readouterr().out
    sanitize_db.sanitize(database)
    assert counts(database) == (3, 5, 1)
    backups = list(database.parent.glob("*.bak"))
    assert len(backups) == 1
    assert counts(backups[0]) == (11, 9, 1)
    sanitize_db.sanitize(database)
    assert counts(database) == (3, 5, 1)
    assert list(database.parent.glob("*.bak")) == backups
    assert "真人" not in capsys.readouterr().out


def test_group_overrides_and_no_self_evidence(database):
    with closing(sqlite3.connect(database)) as db, db:
        db.execute("DELETE FROM messages")
    sanitize_db.sanitize(database, bot_id=42)
    assert counts(database) == (3, 9, 0)
    sanitize_db.sanitize(database, bot_id=42, home_groups=[20], foreign_groups=[10, 20])
    assert counts(database) == (3, 8, 0)


def test_ambiguous_identity_requires_override(database):
    with closing(sqlite3.connect(database)) as db, db:
        db.execute(
            "INSERT INTO messages VALUES (2, 'group', 10, 2, 43, 'bot', 0, '[]', '', 1)"
        )
    with pytest.raises(ValueError, match="multiple self identities"):
        sanitize_db.sanitize(database)
    assert counts(database) == (11, 9, 2)
    assert not list(database.parent.glob("*.bak"))
    sanitize_db.sanitize(database, bot_id=42)
    assert counts(database) == (3, 5, 2)


def test_rollback_on_delete_failure(database):
    with closing(sqlite3.connect(database)) as db, db:
        db.execute(
            "CREATE TRIGGER block_cleanup BEFORE DELETE ON expressions BEGIN SELECT RAISE(ABORT, 'blocked'); END"
        )
    with pytest.raises(sqlite3.IntegrityError):
        sanitize_db.sanitize(database)
    assert counts(database) == (11, 9, 1)
    assert counts(next(database.parent.glob("*.bak"))) == (11, 9, 1)


def test_missing_database_is_not_created(tmp_path):
    path = tmp_path / "missing.db"
    with pytest.raises(FileNotFoundError):
        sanitize_db.sanitize(path)
    assert not path.exists()


def test_wal_backup_includes_committed_rows(database):
    with closing(sqlite3.connect(database)) as db:
        db.execute("PRAGMA journal_mode=WAL")
        db.execute(
            "UPDATE person_facts SET person_id = ? WHERE person_id = 42",
            (sanitize_db.DEFAULT_BOT_ID,),
        )
        db.execute("DELETE FROM messages")
        db.commit()
        sanitize_db.sanitize(database, foreign_groups=[20])
        assert counts(database) == (3, 5, 0)
        assert counts(next(database.parent.glob("*.bak"))) == (11, 9, 0)
