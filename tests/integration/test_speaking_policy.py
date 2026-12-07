"""Tests for scripts/eval_speaking_policy.py and the chat prompt templates (no network,
no real model)."""

from __future__ import annotations

import copy
import json
import re
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))

import eval_speaking_policy as policy


def chat_ok(ms: int = 12, purpose: str = "chat") -> str:
    return (
        f"[info] {purpose} call for group:1 in {ms} ms: "
        "10 in / 2 out / 0 cache read / 0 cache write tokens\n"
    )


def silent_stdout() -> str:
    return (
        "PROBE dyad-1 line 4: expect other/silent, got silent/-\n"
        "SUMMARY intrusions 0/1, misses 0/0, to_her agreement 0/0\n"
    )


def spoke_stdout() -> str:
    return (
        "PROBE dyad-1 line 4: expect her/speak, got spoke/called\n"
        "SUMMARY intrusions 0/0, misses 0/1, to_her agreement 1/1\n"
    )


def test_valid_silent_probe_is_valid() -> None:
    result = policy.evaluate_output(
        returncode=0,
        stdout=silent_stdout(),
        stderr=chat_ok(12),
        scenario="dyad-1",
        expect_line=4,
        expect={"speak": False, "to_her": "other"},
    )
    assert result["status"] == "valid"
    assert result["spoke"] is False
    assert result["to_her"] is None
    assert result["decision_error"] is None
    assert result["model_ms"] == 12
    assert result["chat_calls"] == 1
    assert result["invalid_reason"] is None


def test_valid_spoken_probe_is_valid() -> None:
    result = policy.evaluate_output(
        returncode=0,
        stdout=spoke_stdout(),
        stderr=chat_ok(),
        scenario="dyad-1",
        expect_line=4,
        expect={"speak": True, "to_her": "her"},
    )
    assert result["status"] == "valid"
    assert result["spoke"] is True
    assert result["to_her"] == "called"
    assert result["decision_error"] is None


def test_provider_failure_is_invalid_even_when_probe_says_silent() -> None:
    stderr = "[error] chat call for group:1 failed after 5 ms: timeout\n"
    result = policy.evaluate_output(
        returncode=0,
        stdout=silent_stdout(),
        stderr=stderr,
        scenario="dyad-1",
        expect_line=4,
        expect={"speak": False, "to_her": "other"},
    )
    assert result["status"] == "invalid"
    assert "service failure" in result["invalid_reason"]
    assert "no successful chat call" in result["invalid_reason"]


def test_exit_code_zero_without_successful_chat_log_is_invalid() -> None:
    result = policy.evaluate_output(
        returncode=0,
        stdout=silent_stdout(),
        stderr="",
        scenario="dyad-1",
        expect_line=4,
        expect={"speak": False, "to_her": "other"},
    )
    assert result["status"] == "invalid"
    assert result["invalid_reason"] == "no successful chat call log"


def test_nonzero_exit_is_invalid_even_with_good_output() -> None:
    result = policy.evaluate_output(
        returncode=1,
        stdout=silent_stdout(),
        stderr=chat_ok(),
        scenario="dyad-1",
        expect_line=4,
        expect={"speak": False, "to_her": "other"},
    )
    assert result["status"] == "invalid"
    assert "exit code 1" in result["invalid_reason"]


@pytest.mark.parametrize(
    "stdout, reason",
    [
        (
            "PROBE dyad-1 line 4: expect other/silent, got silent/-\n",
            "SUMMARY",
        ),
        (
            silent_stdout()
            + "PROBE dyad-1 line 4: expect other/silent, got silent/-\n",
            "PROBE",
        ),
        (
            silent_stdout()
            + "SUMMARY intrusions 0/1, misses 0/0, to_her agreement 0/0\n",
            "SUMMARY",
        ),
        (
            (
                "PROBE another line 4: expect other/silent, got silent/-\n"
                "SUMMARY intrusions 0/1, misses 0/0, to_her agreement 0/0\n"
            ),
            "scenario",
        ),
        (
            (
                "PROBE dyad-1 line 5: expect other/silent, got silent/-\n"
                "SUMMARY intrusions 0/1, misses 0/0, to_her agreement 0/0\n"
            ),
            "line number",
        ),
        (
            (
                "PROBE dyad-1 line 4: expect other/speak, got silent/-\n"
                "SUMMARY intrusions 0/1, misses 0/0, to_her agreement 0/0\n"
            ),
            "expectation",
        ),
        (
            (
                "PROBE dyad-1 line 4: expect other/silent, got silent/-\n"
                "SUMMARY intrusions 1/1, misses 0/0, to_her agreement 0/0\n"
            ),
            "SUMMARY totals",
        ),
    ],
)
def test_malformed_or_duplicate_output_is_invalid(stdout: str, reason: str) -> None:
    result = policy.evaluate_output(
        returncode=0,
        stdout=stdout,
        stderr=chat_ok(),
        scenario="dyad-1",
        expect_line=4,
        expect={"speak": False, "to_her": "other"},
    )
    assert result["status"] == "invalid"
    assert reason in result["invalid_reason"]


def test_probe_substring_inside_reply_is_not_a_second_line() -> None:
    stdout = (
        "PROBE dyad-1 line 4: expect other/silent, got spoke/other INTRUSION"
        "  「这就是 PROBE dyad-1 line 4: expect other/silent, got silent/-」\n"
        "SUMMARY intrusions 1/1, misses 0/0, to_her agreement 1/1\n"
    )
    result = policy.evaluate_output(
        returncode=0,
        stdout=stdout,
        stderr=chat_ok(),
        scenario="dyad-1",
        expect_line=4,
        expect={"speak": False, "to_her": "other"},
    )
    assert result["status"] == "valid"
    assert result["spoke"] is True
    assert result["decision_error"] == "intrusion"


def make_scenario(name: str, speak: bool | None) -> policy.Scenario:
    return policy.Scenario(
        name=name,
        index=0,
        lines=('{"scenario": "x"}',),
        expect={"speak": speak, "to_her": ""},
        expect_line=1,
        sha256="0" * 64,
    )


def make_result(
    cell: policy.Cell,
    scenario: str,
    speak: bool | None,
    spoke: bool,
    status: str = "valid",
) -> dict:
    return {
        "cell": cell.name,
        "scenario": scenario,
        "expect": {"speak": speak, "to_her": ""},
        "spoke": spoke,
        "status": status,
        "decision_error": None,
        "invalid_reason": None if status == "valid" else "provider failed",
    }


def test_optional_never_counts_as_miss_or_intrusion() -> None:
    cell = policy.Cell("current", "current")
    scenarios = [
        make_scenario("optional-spoke", None),
        make_scenario("optional-silent", None),
        make_scenario("must-reply", True),
        make_scenario("must-silent", False),
    ]
    results = [
        make_result(cell, "optional-spoke", None, True),
        make_result(cell, "optional-silent", None, False),
        make_result(cell, "must-reply", True, False),
        make_result(cell, "must-silent", False, True),
        # An invalid silent request must not become a silent victory.
        make_result(cell, "must-silent", False, False, status="invalid"),
    ]
    summary = policy.aggregate_results([cell], scenarios, results)
    stats = summary["cells"][cell.name]
    assert stats["runs"] == 5
    assert stats["valid"] == 4
    assert stats["invalid"] == 1
    assert stats["optional_total"] == 2
    assert stats["optional_spoke"] == 1
    assert stats["optional_rate"] == 0.5
    assert stats["misses"] == 1
    assert stats["should_speak"] == 1
    assert stats["intrusions"] == 1
    assert stats["should_be_silent"] == 1
    assert summary["overall"]["optional_total"] == 2
    assert summary["scenario_union"] == {
        "reply": ["must-reply"],
        "silent": ["must-silent"],
        "optional": ["optional-spoke", "optional-silent"],
    }


def test_run_order_is_seeded_and_recorded() -> None:
    cells = policy.make_cells()
    scenarios = [make_scenario("a", False), make_scenario("b", True)]
    first = policy.build_runs(cells, scenarios, 2)
    second = policy.build_runs(cells, scenarios, 2)
    assert [
        (run.order, run.cell.name, run.scenario.name, run.repeat) for run in first
    ] == [(run.order, run.cell.name, run.scenario.name, run.repeat) for run in second]
    assert [run.order for run in first] == list(range(len(first)))
    assert len(first) == len(cells) * len(scenarios) * 2
    assert len(
        {(run.cell.name, run.scenario.name, run.repeat) for run in first}
    ) == len(first)


def test_compose_prompt_replaces_only_situation_and_keeps_placeholders() -> None:
    template = "head {situation} tail {name}\n{reply_rules}\n"
    composed = policy.compose_prompt(template, "candidate {name}")
    assert composed == "head candidate {name} tail {name}\n{reply_rules}\n"
    assert template == "head {situation} tail {name}\n{reply_rules}\n"


@pytest.mark.parametrize(
    "template",
    ["no placeholder", "{situation} and {situation}"],
)
def test_compose_prompt_requires_exactly_one_situation(template: str) -> None:
    with pytest.raises(policy.EvalError, match="exactly one"):
        policy.compose_prompt(template, "candidate")


PROMPTS = ROOT / "lilia" / "prompts"

# The rules switch with the deployment, so only their presence matters here.
PROMPT_RULES = {
    "memory_rule": "- 有人问到以前的事时，先用 search_history 查。\n",
    "search_rule": "- 有人提到具体的新闻时，先用 search_web 查一下。\n",
    "sticker_rule": "- 群里大家常用表情包回应。\n",
}
SPEAKER_ROLE = (
    "你在 QQ 聊天里就是{name}（下面说的「她」就是你）：每次决定她接下来要不要说话。"
)
PLACEHOLDER = re.compile(r"\{[A-Za-z_][A-Za-z0-9_]*\}")


def fill_template(text: str, values: dict[str, str]) -> str:
    """Fill known {key} placeholders in one pass, like chat::fill_template()."""

    out: list[str] = []
    index = 0
    while index < len(text):
        if text[index] == "{":
            for key, value in values.items():
                if text.startswith(key + "}", index + 1):
                    out.append(value)
                    index += len(key) + 2
                    break
            else:
                out.append("{")
                index += 1
            continue
        out.append(text[index])
        index += 1
    return "".join(out)


def read_prompt(name: str) -> str:
    return (PROMPTS / name).read_text(encoding="utf-8")


def turn_prompt(chat_type: str) -> tuple[str, str]:
    """Fill the real prompt files the way Responder::run_turn() does."""

    name = "莉莉娅"
    role = fill_template(SPEAKER_ROLE, {"name": name})
    voice = read_prompt("voice.md").rstrip("\r\n")
    reply_rules = fill_template(read_prompt("reply_text.md"), {"voice": voice})
    reply_rules = reply_rules.rstrip("\n")
    values = {
        "name": name,
        "role": role,
        "reply_rules": reply_rules,
        "persona": read_prompt("persona.md"),
        **PROMPT_RULES,
    }
    situation = fill_template(read_prompt(f"chat_{chat_type}.md"), values).rstrip(
        "\r\n"
    )
    values["situation"] = situation
    return fill_template(read_prompt("chat.md"), values), situation


def test_real_prompt_templates_fill_completely() -> None:
    """The shipped templates leave no placeholder behind, in either chat kind."""

    chat_template = read_prompt("chat.md")
    assert chat_template.count("{situation}") == 1
    voice = read_prompt("voice.md").rstrip("\r\n")
    for chat_type in ("group", "private"):
        assert "{situation}" not in read_prompt(f"chat_{chat_type}.md")
        prompt, situation = turn_prompt(chat_type)
        assert situation.strip(), chat_type
        assert prompt.count(situation) == 1, chat_type
        assert PLACEHOLDER.findall(prompt) == [], chat_type
        assert voice in prompt, chat_type


def test_run_config_changes_only_evaluation_knobs() -> None:
    base = {
        "model": {
            "model": "main-model",
            "helper_model": "helper-model",
            "vision_model": "vision-model",
            "base_url": "https://example.invalid/anthropic",
            "chat_base_url": "https://chat.invalid/anthropic",
            "api_key": "$MODEL_KEY",
            "fallbacks": [{"model": "p"}],
            "helper_fallbacks": [{"model": "h"}],
        },
        "decision": {"enabled": True, "speaking_gate": True},
        "data_dir": "old-data",
        "chat": {"groups": [1]},
    }
    before = copy.deepcopy(base)
    data_dir = Path("run-data")
    config = policy.make_run_config(base, data_dir)

    assert config is not base
    assert config["model"] is not base["model"]
    assert config["model"]["fallbacks"] == []
    assert config["model"]["helper_fallbacks"] == []
    assert config["decision"]["enabled"] is False
    assert config["data_dir"] == str(data_dir)
    assert config["model"]["model"] == "main-model"
    assert config["model"]["base_url"] == "https://example.invalid/anthropic"
    assert config["model"]["chat_base_url"] == "https://chat.invalid/anthropic"
    assert config["model"]["api_key"] == "$MODEL_KEY"
    assert config["chat"] == {"groups": [1]}
    assert base == before


def test_cases_contract_accepts_one_final_expect_per_contiguous_scenario(
    tmp_path: Path,
) -> None:
    path = tmp_path / "cases.jsonl"
    path.write_text(
        '{"scenario": "a", "text": "one"}\n'
        '{"scenario": "a", "text": "two", '
        '"expect": {"to_her": "other", "speak": false}}\n'
        '{"scenario": "b", "text": "three", '
        '"expect": {"to_her": "group", "speak": null}}\n',
        encoding="utf-8",
    )
    scenarios, digest = policy.load_cases(path)
    assert len(scenarios) == 2
    assert scenarios[0].name == "a"
    assert scenarios[0].expect_line == 2
    assert scenarios[0].lines[1].endswith("false}}")
    assert scenarios[1].name == "b"
    assert scenarios[1].expect["speak"] is None
    assert digest == policy.sha256_file(path)


@pytest.mark.parametrize(
    "text, reason",
    [
        (
            (
                '{"scenario": "a", "expect": {"speak": false}}\n'
                '{"scenario": "a", "text": "late"}\n'
            ),
            "last line",
        ),
        (
            (
                '{"scenario": "a", "expect": {"speak": false}}\n'
                '{"scenario": "a", "expect": {"speak": true}}\n'
            ),
            "two expects",
        ),
        (
            (
                '{"scenario": "a", "expect": {"speak": false}}\n'
                '{"scenario": "b", "expect": {"speak": false}}\n'
                '{"scenario": "a", "text": "again"}\n'
            ),
            "not contiguous",
        ),
        (
            '{"scenario": "a", "expect": {"to_her": "her"}}\n',
            "expect.speak",
        ),
        (
            '{"scenario": "a", "expect": {"speak": 1}}\n',
            "expect.speak",
        ),
        ("", "no scenarios"),
    ],
)
def test_cases_contract_rejections(tmp_path: Path, text: str, reason: str) -> None:
    path = tmp_path / "cases.jsonl"
    path.write_text(text, encoding="utf-8")
    with pytest.raises(policy.CasesError, match=reason):
        policy.load_cases(path)


def test_config_allows_whole_line_comments_but_keeps_slashes_in_strings(
    tmp_path: Path,
) -> None:
    path = tmp_path / "config.json"
    path.write_text(
        "// a whole-line comment\n"
        '{"model": {"model": "m", "api_key": "$MODEL_KEY", '
        '"base_url": "https://example.invalid//v1"}}\n',
        encoding="utf-8",
    )
    config = policy.load_config(path)
    assert config["model"]["base_url"] == "https://example.invalid//v1"


def test_config_rejects_literal_secret_without_echoing_it(tmp_path: Path) -> None:
    path = tmp_path / "config.json"
    secret = "sk-live-should-never-leak"
    path.write_text(
        json.dumps({"model": {"model": "m", "api_key": secret}}),
        encoding="utf-8",
    )
    with pytest.raises(policy.ConfigError) as error:
        policy.load_config(path)
    assert secret not in str(error.value)


def test_execute_run_uses_a_fresh_process_and_writes_artifacts(
    tmp_path: Path,
) -> None:
    cell = policy.Cell("current", "current")
    scenario = policy.Scenario(
        name="a",
        index=0,
        lines=('{"scenario": "a", "expect": {"to_her": "", "speak": false}}',),
        expect={"speak": False, "to_her": ""},
        expect_line=1,
        sha256="0" * 64,
    )
    out = tmp_path / "out"
    policy.ensure_output_dir(out, create=True)
    prompt_paths, case_paths = policy.prepare_artifacts(
        out,
        [scenario],
        [cell],
        {
            "current": "current {name}\n",
            "candidate": "candidate {name}\n",
        },
    )
    base_config = {
        "model": {
            "model": "main-model",
            "api_key": "$MODEL_KEY",
            "fallbacks": [{"model": "p"}],
            "helper_fallbacks": [{"model": "h"}],
        }
    }
    before = copy.deepcopy(base_config)
    commands: list[list[str]] = []

    def fake_runner(command: list[str], timeout: int) -> subprocess.CompletedProcess:
        commands.append(command)
        return subprocess.CompletedProcess(
            command,
            0,
            stdout=(
                "PROBE a line 1: expect /silent, got silent/-\n"
                "SUMMARY intrusions 0/1, misses 0/0, "
                "to_her agreement 0/0\n"
            ),
            stderr=chat_ok(),
        )

    context = policy.RunContext(
        out=out,
        binary=tmp_path / "lilia",
        base_config=base_config,
        case_paths=case_paths,
        prompt_paths=prompt_paths,
        timeout=5,
        runner=fake_runner,
    )
    result = policy.execute_run(
        policy.Run(0, cell, scenario, 1),
        context,
    )

    assert result["status"] == "valid"
    assert result["spoke"] is False
    assert len(commands) == 1
    command = commands[0]
    assert command[0] == str(tmp_path / "lilia")
    assert command[1:3] == ["replay", str(case_paths["a"])]
    assert "--probe" in command
    assert command[command.index("--repeat") + 1] == "1"
    assert command[command.index("--config") + 1].endswith("config.json")
    assert command[command.index("--chat-prompt") + 1] == str(prompt_paths["current"])
    assert not {"--habits", "--stickers", "--probe-db"} & set(command)
    assert base_config == before

    run_dir = (out / result["stdout_path"]).parent
    config = json.loads((run_dir / "config.json").read_text(encoding="utf-8"))
    assert config["model"]["fallbacks"] == []
    assert config["model"]["helper_fallbacks"] == []
    assert config["model"]["model"] == "main-model"
    assert Path(config["data_dir"]).is_dir()
    assert (out / result["stdout_path"]).is_file()
    assert (out / result["stderr_path"]).is_file()


def test_timeout_is_invalid_and_keeps_partial_output(tmp_path: Path) -> None:
    cell = policy.Cell("current", "current")
    scenario = policy.Scenario(
        name="a",
        index=0,
        lines=('{"scenario": "a", "expect": {"to_her": "", "speak": false}}',),
        expect={"speak": False, "to_her": ""},
        expect_line=1,
        sha256="0" * 64,
    )
    out = tmp_path / "out"
    policy.ensure_output_dir(out, create=True)
    prompt_paths, case_paths = policy.prepare_artifacts(
        out,
        [scenario],
        [cell],
        {"current": "current\n", "candidate": "candidate\n"},
    )

    def timeout_runner(command: list[str], timeout: int) -> subprocess.CompletedProcess:
        raise subprocess.TimeoutExpired(command, timeout, output="partial", stderr="")

    context = policy.RunContext(
        out=out,
        binary=tmp_path / "lilia",
        base_config={"model": {"model": "main-model"}},
        case_paths=case_paths,
        prompt_paths=prompt_paths,
        timeout=5,
        runner=timeout_runner,
    )
    result = policy.execute_run(policy.Run(0, cell, scenario, 1), context)
    assert result["status"] == "invalid"
    assert result["timed_out"] is True
    assert result["invalid_reason"] == "timeout"
    assert result["exit_code"] is None
    assert (out / result["stdout_path"]).read_text(encoding="utf-8") == "partial"


def test_output_directory_is_never_overwritten(tmp_path: Path) -> None:
    out = tmp_path / "out"
    out.mkdir()
    kept = out / "keep.txt"
    kept.write_text("keep", encoding="utf-8")
    with pytest.raises(policy.EvalError, match="not empty"):
        policy.ensure_output_dir(out, create=True)
    assert kept.read_text(encoding="utf-8") == "keep"

    empty = tmp_path / "empty"
    empty.mkdir()
    policy.ensure_output_dir(empty, create=True)
    assert empty.is_dir()

    fresh = tmp_path / "fresh"
    policy.ensure_output_dir(fresh, create=True)
    assert fresh.is_dir()


def test_dry_run_plan_contains_no_config_values_or_secrets(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    config_path = tmp_path / "config.json"
    config_path.write_text(
        "// secrets are references only\n"
        + json.dumps(
            {
                "model": {
                    "model": "main-model",
                    "helper_model": "helper-model",
                    "vision_model": "vision-model",
                    "base_url": "https://private.invalid/anthropic",
                    "api_key": "$MODEL_KEY",
                },
                "onebot": {"access_token": "$ONEBOT_TOKEN"},
            }
        ),
        encoding="utf-8",
    )
    cases_path = tmp_path / "cases.jsonl"
    cases_path.write_text(
        '{"scenario": "a", "text": "hello", '
        '"expect": {"to_her": "other", "speak": false}}\n',
        encoding="utf-8",
    )
    candidate = tmp_path / "candidate.md"
    candidate.write_text("candidate {name}\n", encoding="utf-8")
    out = tmp_path / "out"

    returncode = policy.main(
        [
            "--binary",
            sys.executable,
            "--config",
            str(config_path),
            "--cases",
            str(cases_path),
            "--candidate-group-prompt",
            str(candidate),
            "--out",
            str(out),
            "--dry-run",
        ]
    )
    captured = capsys.readouterr()
    assert returncode == 0
    assert '"dry_run": true' in captured.out
    assert "main-model" in captured.out
    assert "https://private.invalid/anthropic" not in captured.out
    assert "MODEL_KEY" not in captured.out
    assert "ONEBOT_TOKEN" not in captured.out
    assert not out.exists()


def test_cli_error_does_not_echo_literal_secret(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    secret = "sk-live-do-not-print"
    config_path = tmp_path / "config.json"
    config_path.write_text(
        json.dumps({"model": {"model": "m", "api_key": secret}}),
        encoding="utf-8",
    )
    cases_path = tmp_path / "cases.jsonl"
    cases_path.write_text(
        '{"scenario": "a", "text": "hello", '
        '"expect": {"to_her": "other", "speak": false}}\n',
        encoding="utf-8",
    )
    candidate = tmp_path / "candidate.md"
    candidate.write_text("candidate\n", encoding="utf-8")

    returncode = policy.main(
        [
            "--binary",
            sys.executable,
            "--config",
            str(config_path),
            "--cases",
            str(cases_path),
            "--candidate-group-prompt",
            str(candidate),
            "--out",
            str(tmp_path / "out"),
            "--dry-run",
        ]
    )
    captured = capsys.readouterr()
    assert returncode == 2
    assert "literal secret" in captured.err
    assert secret not in captured.out
    assert secret not in captured.err
