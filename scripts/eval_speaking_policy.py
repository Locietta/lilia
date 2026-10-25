#!/usr/bin/env python3
"""Evaluate lilia's speaking policy on replay probe cases.

Four cells compare `model.planner_writes` (false/true) with the current group
prompt or a candidate group prompt.  Every (scenario, repeat, cell) is one
fresh `lilia replay ... --probe --repeat 1` process with its own in-memory
database and data directory.

The probe has no continuing memory and no real timers: it only checks one
decision on the last line of a scenario.  This tool therefore cannot claim to
validate long conversations or wall-clock behaviour.

Only the Python standard library is used.  Secrets are never resolved: the
config's environment references are passed through to the child process, and
the caller supplies the environment.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import copy
import hashlib
import json
import os
import random
import re
import shutil
import subprocess
import sys
import time
from collections.abc import Callable, Iterable
from dataclasses import dataclass, replace
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
PLANNER_TEMPLATE = ROOT / "lilia" / "prompts" / "planner.md"
CURRENT_GROUP_PROMPT = ROOT / "lilia" / "prompts" / "planner_group.md"

SHUFFLE_SEED = 0x5EED
MAX_JOBS = 64
PROBE_PREFIX = "PROBE "
SUMMARY_PREFIX = "SUMMARY "
SITUATION = "{situation}"

SUCCESS_CALL_RE = re.compile(
    r"\b(planner|writer|select|selector) call for .+? in (\d+) ms:"
)
SERVICE_WORD_RE = re.compile(r"\b(planner|writer|select|selector)\b", re.IGNORECASE)


class EvalError(Exception):
    """A fatal configuration, input or output error."""


class ConfigError(EvalError):
    """The config could not be used safely."""


class CasesError(EvalError):
    """The replay cases do not follow the probe contract."""


class ParseError(EvalError):
    """A run's stdout does not have the expected probe protocol."""


@dataclass(frozen=True)
class Scenario:
    """One replay scenario: its raw lines and its final expectation."""

    name: str
    index: int
    lines: tuple[str, ...]
    expect: dict[str, Any]
    expect_line: int
    sha256: str


@dataclass(frozen=True)
class Cell:
    name: str
    planner_writes: bool
    group_prompt: str


@dataclass(frozen=True)
class Run:
    order: int
    cell: Cell
    scenario: Scenario
    repeat: int


@dataclass(frozen=True)
class Probe:
    line_number: int
    spoke: bool
    to_her: str
    verdict: str
    summary: tuple[int, int, int, int, int, int]


@dataclass(frozen=True)
class Health:
    planner_calls: int
    writer_calls: int
    selector_calls: int
    model_ms: int | None
    failure: bool


@dataclass(frozen=True)
class RunContext:
    out: Path
    binary: Path
    base_config: dict[str, Any]
    case_paths: dict[str, Path]
    prompt_paths: dict[str, Path]
    timeout: int
    runner: Callable[[list[str], int], Any]


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as file:
        for block in iter(lambda: file.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def sha256_text(text: str) -> str:
    return sha256_bytes(text.encode("utf-8"))


def strip_line_comments(text: str) -> str:
    """Remove only lines whose first non-space characters are `//`."""

    kept: list[str] = []
    for line in text.splitlines(keepends=True):
        if line.lstrip().startswith("//"):
            ending = line[len(line.rstrip("\r\n")) :]
            kept.append(ending)
        else:
            kept.append(line)
    return "".join(kept)


def read_text(path: Path, description: str) -> str:
    try:
        return path.read_text(encoding="utf-8")
    except OSError:
        raise EvalError(f"cannot read {description}: {path}") from None
    except UnicodeDecodeError:
        raise EvalError(f"{description} is not valid UTF-8: {path}") from None


def _secret_key(key: str) -> bool:
    return key == "api_key" or key.endswith("_api_key") or key == "access_token"


def validate_no_literal_secrets(value: Any) -> None:
    """Refuse literal secrets so the tool never copies them into its output."""

    if isinstance(value, dict):
        for key, item in value.items():
            if (
                isinstance(item, str)
                and _secret_key(key)
                and item
                and not item.startswith("$")
            ):
                raise ConfigError(
                    "config contains a literal secret; use an environment reference"
                )
            validate_no_literal_secrets(item)
    elif isinstance(value, list):
        for item in value:
            validate_no_literal_secrets(item)


def load_config(path: Path) -> dict[str, Any]:
    text = read_text(path, "config").removeprefix("\ufeff")
    try:
        config = json.loads(strip_line_comments(text))
    except json.JSONDecodeError as error:
        raise ConfigError(
            f"config has invalid JSON at line {error.lineno}, column {error.colno}"
        ) from None
    if not isinstance(config, dict):
        raise ConfigError("config must be a JSON object")
    if not isinstance(config.get("model"), dict):
        raise ConfigError("config must contain a model object")
    validate_no_literal_secrets(config)
    return config


def load_cases(path: Path) -> tuple[list[Scenario], str]:
    """Load and validate the native replay JSONL probe contract.

    Scenarios are contiguous groups, each with exactly one `expect`, and that
    expectation is the group's last line.  `expect.speak` is true, false or
    null.
    """

    text = read_text(path, "cases").removeprefix("\ufeff")
    raw_hash = sha256_file(path)
    scenarios: list[Scenario] = []
    seen: set[str] = set()
    current_name: str | None = None
    current_lines: list[str] = []
    current_expect: dict[str, Any] | None = None
    current_expect_line: int | None = None

    def finish() -> None:
        nonlocal current_name, current_lines, current_expect, current_expect_line
        if current_name is None:
            return
        if current_expect is None or current_expect_line is None:
            raise CasesError(
                f"cases:{len(scenarios) + 1}: scenario {current_name!r} has no expect"
            )
        if current_expect_line != len(current_lines):
            raise CasesError(
                f"cases: scenario {current_name!r} expect is not its last line"
            )
        body = "\n".join(current_lines) + "\n"
        scenarios.append(
            Scenario(
                name=current_name,
                index=len(scenarios),
                lines=tuple(current_lines),
                expect=current_expect,
                expect_line=current_expect_line,
                sha256=sha256_text(body),
            )
        )
        current_name = None
        current_lines = []
        current_expect = None
        current_expect_line = None

    for line_number, line in enumerate(text.splitlines(), 1):
        if not line.strip():
            continue
        try:
            item = json.loads(line)
        except json.JSONDecodeError as error:
            raise CasesError(
                f"cases:{line_number}: invalid JSON at column {error.colno}"
            ) from None
        if not isinstance(item, dict):
            raise CasesError(f"cases:{line_number}: expected a JSON object")
        scenario = item.get("scenario")
        if not isinstance(scenario, str) or not scenario.strip():
            raise CasesError(f"cases:{line_number}: scenario must be a string")
        if "\n" in scenario or "\r" in scenario:
            raise CasesError(f"cases:{line_number}: scenario must be one line")
        if current_name is None or scenario != current_name:
            if scenario in seen:
                raise CasesError(
                    f"cases:{line_number}: scenario {scenario!r} is not contiguous"
                )
            finish()
            seen.add(scenario)
            current_name = scenario
        current_lines.append(line)
        if "expect" in item:
            if current_expect is not None:
                raise CasesError(
                    f"cases:{line_number}: scenario {scenario!r} has two expects"
                )
            expect = item["expect"]
            if not isinstance(expect, dict):
                raise CasesError(f"cases:{line_number}: expect must be a JSON object")
            if "speak" not in expect:
                raise CasesError(f"cases:{line_number}: expect.speak is required")
            speak = expect["speak"]
            if speak is not True and speak is not False and speak is not None:
                raise CasesError(
                    f"cases:{line_number}: expect.speak must be true, false or null"
                )
            to_her = expect.get("to_her", "")
            if not isinstance(to_her, str):
                raise CasesError(f"cases:{line_number}: expect.to_her must be a string")
            current_expect = {"speak": speak, "to_her": to_her}
            current_expect_line = len(current_lines)
    finish()
    if not scenarios:
        raise CasesError("cases contain no scenarios")
    return scenarios, raw_hash


def compose_prompt(template: str, group_prompt: str) -> str:
    """Put the group prompt into the planner template's only {situation}."""

    count = template.count(SITUATION)
    if count != 1:
        raise EvalError(
            f"planner template must contain exactly one {SITUATION} (found {count})"
        )
    return template.replace(SITUATION, group_prompt, 1)


def make_run_config(
    base: dict[str, Any], planner_writes: bool, data_dir: Path
) -> dict[str, Any]:
    """Deep-copy the base config and change only the four evaluation knobs."""

    config = copy.deepcopy(base)
    model = config.get("model")
    if not isinstance(model, dict):
        raise ConfigError("config must contain a model object")
    model["planner_writes"] = planner_writes
    model["writer_fallbacks"] = []
    model["planner_fallbacks"] = []
    model["helper_fallbacks"] = []
    model["cache_keepalive_minutes"] = 0
    config["data_dir"] = str(data_dir)
    return config


def make_cells() -> list[Cell]:
    return [
        Cell("writes-false-current", False, "current"),
        Cell("writes-false-candidate", False, "candidate"),
        Cell("writes-true-current", True, "current"),
        Cell("writes-true-candidate", True, "candidate"),
    ]


def build_runs(
    cells: Iterable[Cell], scenarios: Iterable[Scenario], repeat: int
) -> list[Run]:
    runs = [
        Run(0, cell, scenario, repetition)
        for cell in cells
        for scenario in scenarios
        for repetition in range(1, repeat + 1)
    ]
    random.Random(SHUFFLE_SEED).shuffle(runs)
    return [replace(run, order=index) for index, run in enumerate(runs)]


def safe_slug(text: str, limit: int = 48) -> str:
    slug = re.sub(r"[^A-Za-z0-9._-]+", "_", text).strip("._-")
    return (slug or "scenario")[:limit]


def run_id(run: Run) -> str:
    return (
        f"{run.order:04d}-{run.cell.name}-rep{run.repeat}-"
        f"{safe_slug(run.scenario.name)}-{run.scenario.sha256[:8]}"
    )


def scenario_path(cases_dir: Path, scenario: Scenario) -> Path:
    return cases_dir / (
        f"{scenario.index:04d}-{safe_slug(scenario.name)}-{scenario.sha256[:8]}.jsonl"
    )


def ensure_private_dir(path: Path) -> None:
    try:
        path.mkdir(parents=True, exist_ok=True, mode=0o700)
    except OSError:
        raise EvalError(f"cannot create output directory: {path}") from None
    if os.name == "posix":
        os.chmod(path, 0o700)


def write_private(path: Path, text: str) -> None:
    ensure_private_dir(path.parent)
    try:
        path.write_text(text, encoding="utf-8", newline="\n")
    except OSError:
        raise EvalError(f"cannot write output file: {path}") from None
    if os.name == "posix":
        os.chmod(path, 0o600)


def write_json_private(path: Path, value: Any) -> None:
    write_private(path, json.dumps(value, ensure_ascii=False, indent=2) + "\n")


def ensure_output_dir(path: Path, create: bool) -> None:
    if path.exists() or path.is_symlink():
        if path.is_symlink() or not path.is_dir():
            raise EvalError("--out exists and is not a directory")
        try:
            nonempty = next(path.iterdir(), None) is not None
        except OSError:
            raise EvalError("cannot inspect --out") from None
        if nonempty:
            raise EvalError("--out is not empty; refusing to overwrite it")
        if create:
            ensure_private_dir(path)
        return
    if create:
        ensure_private_dir(path)


def parse_summary(line: str) -> tuple[int, int, int, int, int, int]:
    match = re.fullmatch(
        r"SUMMARY intrusions (\d+)/(\d+), misses (\d+)/(\d+), "
        r"to_her agreement (\d+)/(\d+)",
        line,
    )
    if match is None:
        raise ParseError("malformed SUMMARY line")
    return tuple(int(value) for value in match.groups())  # type: ignore[return-value]


def parse_probe_stdout(
    stdout: str, scenario: str, expect_line: int, expect: dict[str, Any]
) -> Probe:
    probe_lines = [
        line for line in stdout.splitlines() if line.startswith(PROBE_PREFIX)
    ]
    summary_lines = [
        line for line in stdout.splitlines() if line.startswith(SUMMARY_PREFIX)
    ]
    if len(probe_lines) != 1:
        raise ParseError(f"expected one PROBE line, found {len(probe_lines)}")
    if len(summary_lines) != 1:
        raise ParseError(f"expected one SUMMARY line, found {len(summary_lines)}")

    line = probe_lines[0]
    prefix = f"PROBE {scenario} line "
    if not line.startswith(prefix):
        raise ParseError("PROBE line is for a different scenario")
    rest = line[len(prefix) :]
    number = re.match(r"^(\d+): ", rest)
    if number is None:
        raise ParseError("malformed PROBE line")
    line_number = int(number.group(1))
    if line_number != expect_line:
        raise ParseError("PROBE line number does not match the case")

    speak = expect["speak"]
    speak_word = "either" if speak is None else "speak" if speak else "silent"
    tail = rest[number.end() :]
    expected_prefix = f"expect {expect['to_her']}/{speak_word}, got "
    if not tail.startswith(expected_prefix):
        raise ParseError("PROBE expectation does not match the case")
    got = tail[len(expected_prefix) :]
    match = re.match(r"^(spoke|silent)/(\S+)(.*)$", got)
    if match is None:
        raise ParseError("malformed PROBE result")
    spoke = match.group(1) == "spoke"
    to_her = match.group(2)
    remainder = match.group(3)
    verdict = remainder.split("  「", 1)[0].strip()
    summary = parse_summary(summary_lines[0])

    should_silent = int(speak is False)
    intrusions = int(speak is False and spoke)
    should_speak = int(speak is True)
    misses = int(speak is True and not spoke)
    judged = int(
        spoke
        and to_her not in {"", "-", "unsure"}
        and expect["to_her"] not in {"", "unsure"}
    )
    her = to_her in {"called", "likely"}
    agreed = int(judged and her == (expect["to_her"] == "her"))
    expected_summary = (
        intrusions,
        should_silent,
        misses,
        should_speak,
        agreed,
        judged,
    )
    if summary != expected_summary:
        raise ParseError("SUMMARY totals do not match the PROBE line")

    return Probe(
        line_number=line_number,
        spoke=spoke,
        to_her=to_her,
        verdict=verdict,
        summary=summary,
    )


def scan_stderr(stderr: str) -> Health:
    planner_calls = 0
    writer_calls = 0
    selector_calls = 0
    model_ms = 0
    saw_duration = False
    failure = False
    for line in stderr.splitlines():
        match = SUCCESS_CALL_RE.search(line)
        if match is not None:
            saw_duration = True
            purpose = match.group(1)
            model_ms += int(match.group(2))
            if purpose == "planner":
                planner_calls += 1
            elif purpose == "writer":
                writer_calls += 1
            else:
                selector_calls += 1
        lowered = line.lower()
        if (
            "planner call failed" in lowered
            or "the reply failed" in lowered
            or ("failed" in lowered and SERVICE_WORD_RE.search(line))
        ):
            failure = True
    return Health(
        planner_calls=planner_calls,
        writer_calls=writer_calls,
        selector_calls=selector_calls,
        model_ms=model_ms if saw_duration else None,
        failure=failure,
    )


def evaluate_output(
    returncode: int,
    stdout: str,
    stderr: str,
    scenario: str,
    expect_line: int,
    expect: dict[str, Any],
) -> dict[str, Any]:
    """Classify one run; exit code 0 alone is never enough for valid."""

    reasons: list[str] = []
    probe: Probe | None = None
    try:
        probe = parse_probe_stdout(stdout, scenario, expect_line, expect)
    except ParseError as error:
        reasons.append(str(error))
    health = scan_stderr(stderr)
    if health.failure:
        reasons.append("service failure in stderr")
    if health.planner_calls == 0:
        reasons.append("no successful planner call log")
    if returncode != 0:
        reasons.append(f"exit code {returncode}")

    decision_errors: list[str] = []
    if probe is not None:
        if expect["speak"] is False and probe.spoke:
            decision_errors.append("intrusion")
        if expect["speak"] is True and not probe.spoke:
            decision_errors.append("miss")
        if "ADDRESSEE" in probe.verdict:
            decision_errors.append("addressee")

    return {
        "status": "valid" if not reasons else "invalid",
        "spoke": probe.spoke if probe is not None else None,
        "to_her": (
            None if probe is None or probe.to_her in {"", "-"} else probe.to_her
        ),
        "expect": {"speak": expect["speak"], "to_her": expect["to_her"]},
        "decision_error": ", ".join(decision_errors) or None,
        "invalid_reason": "; ".join(reasons) or None,
        "model_ms": health.model_ms,
        "planner_calls": health.planner_calls,
        "writer_calls": health.writer_calls,
        "selector_calls": health.selector_calls,
    }


def run_subprocess(
    command: list[str], timeout: int
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        command,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
        check=False,
    )


def _as_text(value: str | bytes | None) -> str:
    if value is None:
        return ""
    if isinstance(value, bytes):
        return value.decode("utf-8", errors="replace")
    return value


def _invalid_run(run: Run, reason: str, elapsed: float) -> dict[str, Any]:
    return {
        "order": run.order,
        "cell": run.cell.name,
        "planner_writes": run.cell.planner_writes,
        "group_prompt": run.cell.group_prompt,
        "scenario": run.scenario.name,
        "repeat": run.repeat,
        "status": "invalid",
        "spoke": None,
        "to_her": None,
        "expect": {
            "speak": run.scenario.expect["speak"],
            "to_her": run.scenario.expect["to_her"],
        },
        "decision_error": None,
        "invalid_reason": reason,
        "model_ms": None,
        "planner_calls": 0,
        "writer_calls": 0,
        "selector_calls": 0,
        "elapsed": round(elapsed, 3),
        "exit_code": None,
        "timed_out": False,
        "stdout_path": None,
        "stderr_path": None,
    }


def execute_run(run: Run, context: RunContext) -> dict[str, Any]:
    directory = context.out / "runs" / run_id(run)
    ensure_private_dir(directory)
    data_dir = directory / "data"
    ensure_private_dir(data_dir)
    config_path = directory / "config.json"
    write_json_private(
        config_path,
        make_run_config(context.base_config, run.cell.planner_writes, data_dir),
    )
    case_path = context.case_paths[run.scenario.name]
    prompt_path = context.prompt_paths[run.cell.group_prompt]
    command = [
        str(context.binary),
        "replay",
        str(case_path),
        "--probe",
        "--repeat",
        "1",
        "--config",
        str(config_path),
        "--planner-prompt",
        str(prompt_path),
    ]
    stdout_path = directory / "stdout.txt"
    stderr_path = directory / "stderr.txt"

    start = time.monotonic()
    timed_out = False
    run_error: str | None = None
    returncode: int | None = None
    stdout = ""
    stderr = ""
    try:
        completed = context.runner(command, context.timeout)
        returncode = int(completed.returncode)
        stdout = _as_text(completed.stdout)
        stderr = _as_text(completed.stderr)
    except subprocess.TimeoutExpired as error:
        timed_out = True
        stdout = _as_text(error.stdout)
        stderr = _as_text(error.stderr)
    except OSError:
        run_error = "could not start the binary"
    elapsed = time.monotonic() - start

    write_private(stdout_path, stdout)
    write_private(stderr_path, stderr)
    relative_stdout = stdout_path.relative_to(context.out).as_posix()
    relative_stderr = stderr_path.relative_to(context.out).as_posix()

    if timed_out:
        result = _invalid_run(run, "timeout", elapsed)
    elif run_error is not None:
        result = _invalid_run(run, run_error, elapsed)
    elif returncode is None:
        result = _invalid_run(run, "missing exit code", elapsed)
    else:
        result = evaluate_output(
            returncode=returncode,
            stdout=stdout,
            stderr=stderr,
            scenario=run.scenario.name,
            expect_line=run.scenario.expect_line,
            expect=run.scenario.expect,
        )
        result.update(
            {
                "order": run.order,
                "cell": run.cell.name,
                "planner_writes": run.cell.planner_writes,
                "group_prompt": run.cell.group_prompt,
                "scenario": run.scenario.name,
                "repeat": run.repeat,
                "elapsed": round(elapsed, 3),
                "exit_code": returncode,
                "timed_out": False,
            }
        )
    result["stdout_path"] = relative_stdout
    result["stderr_path"] = relative_stderr
    if timed_out:
        result["timed_out"] = True
    return result


def _model_names(config: dict[str, Any]) -> dict[str, str]:
    model = config.get("model")
    if not isinstance(model, dict):
        return {}
    names: dict[str, str] = {}
    for key in ("model", "planner_model", "helper_model", "vision_model"):
        value = model.get(key)
        if isinstance(value, str):
            names[key] = value
    return names


def build_manifest(
    *,
    config: dict[str, Any],
    scenarios: list[Scenario],
    cells: list[Cell],
    runs: list[Run],
    repeat: int,
    timeout: int,
    jobs: int,
    binary_hash: str,
    cases_hash: str,
    config_hash: str,
    prompt_hashes: dict[str, str],
    dry_run: bool,
) -> dict[str, Any]:
    """Build the allow-listed plan; never include config values or secrets."""

    return {
        "tool": "eval_speaking_policy",
        "version": 1,
        "dry_run": dry_run,
        "seed": SHUFFLE_SEED,
        "repeat": repeat,
        "timeout_seconds": timeout,
        "jobs": jobs,
        "model_names": _model_names(config),
        "hashes": {
            "binary_sha256": binary_hash,
            "cases_sha256": cases_hash,
            "config_sha256": config_hash,
            "planner_template_sha256": prompt_hashes["template"],
            "current_group_prompt_sha256": prompt_hashes["current"],
            "candidate_group_prompt_sha256": prompt_hashes["candidate"],
            "composed_current_sha256": prompt_hashes["composed_current"],
            "composed_candidate_sha256": prompt_hashes["composed_candidate"],
        },
        "write_pipelines": [
            {"name": "writer", "planner_writes": False},
            {"name": "planner-writes", "planner_writes": True},
        ],
        "group_prompts": ["current", "candidate"],
        "cells": [
            {
                "name": cell.name,
                "planner_writes": cell.planner_writes,
                "group_prompt": cell.group_prompt,
            }
            for cell in cells
        ],
        "scenarios": [
            {
                "scenario": scenario.name,
                "sha256": scenario.sha256,
                "lines": len(scenario.lines),
                "expect": {
                    "speak": scenario.expect["speak"],
                    "to_her": scenario.expect["to_her"],
                },
            }
            for scenario in scenarios
        ],
        "execution_order": [
            {
                "order": run.order,
                "cell": run.cell.name,
                "scenario": run.scenario.name,
                "repeat": run.repeat,
            }
            for run in runs
        ],
    }


def aggregate_results(
    cells: list[Cell], scenarios: list[Scenario], results: list[dict[str, Any]]
) -> dict[str, Any]:
    stats: dict[str, dict[str, Any]] = {}
    for cell in cells:
        stats[cell.name] = {
            "runs": 0,
            "valid": 0,
            "invalid": 0,
            "intrusions": 0,
            "should_be_silent": 0,
            "misses": 0,
            "should_speak": 0,
            "optional_spoke": 0,
            "optional_total": 0,
            "addressee_errors": 0,
            "invalid_reasons": {},
            "scenarios": [scenario.name for scenario in scenarios],
        }

    for result in results:
        cell = stats.get(result["cell"])
        if cell is None:
            continue
        cell["runs"] += 1
        if result["status"] != "valid":
            cell["invalid"] += 1
            reason = result.get("invalid_reason") or "unknown"
            cell["invalid_reasons"][reason] = cell["invalid_reasons"].get(reason, 0) + 1
            continue
        cell["valid"] += 1
        expect = result["expect"]
        spoke = bool(result["spoke"])
        if expect["speak"] is False:
            cell["should_be_silent"] += 1
            if spoke:
                cell["intrusions"] += 1
        elif expect["speak"] is True:
            cell["should_speak"] += 1
            if not spoke:
                cell["misses"] += 1
        else:
            cell["optional_total"] += 1
            if spoke:
                cell["optional_spoke"] += 1
        if result.get("decision_error") and "addressee" in result["decision_error"]:
            cell["addressee_errors"] += 1

    for cell in stats.values():
        total = cell["optional_total"]
        cell["optional_rate"] = cell["optional_spoke"] / total if total else None

    scenario_union = {
        "reply": [
            scenario.name for scenario in scenarios if scenario.expect["speak"] is True
        ],
        "silent": [
            scenario.name for scenario in scenarios if scenario.expect["speak"] is False
        ],
        "optional": [
            scenario.name for scenario in scenarios if scenario.expect["speak"] is None
        ],
    }
    overall = {
        key: sum(cell[key] for cell in stats.values())
        for key in (
            "runs",
            "valid",
            "invalid",
            "intrusions",
            "should_be_silent",
            "misses",
            "should_speak",
            "optional_spoke",
            "optional_total",
            "addressee_errors",
        )
    }
    overall["optional_rate"] = (
        overall["optional_spoke"] / overall["optional_total"]
        if overall["optional_total"]
        else None
    )
    return {
        "scenario_union": scenario_union,
        "cells": stats,
        "overall": overall,
    }


def format_aggregate(name: str, data: dict[str, Any]) -> str:
    return (
        f"[aggregate] cell={name} valid={data['valid']} invalid={data['invalid']} "
        f"intrusion={data['intrusions']}/{data['should_be_silent']} "
        f"miss={data['misses']}/{data['should_speak']} "
        f"optional={data['optional_spoke']}/{data['optional_total']}"
    )


def prepare_artifacts(
    out: Path,
    scenarios: list[Scenario],
    cells: list[Cell],
    composed: dict[str, str],
) -> tuple[dict[str, Path], dict[str, Path]]:
    prompts_dir = out / "prompts"
    cases_dir = out / "cases"
    runs_dir = out / "runs"
    for directory in (prompts_dir, cases_dir, runs_dir):
        ensure_private_dir(directory)

    prompt_paths: dict[str, Path] = {}
    for variant in ("current", "candidate"):
        path = prompts_dir / f"{variant}.md"
        write_private(path, composed[variant])
        prompt_paths[variant] = path

    case_paths: dict[str, Path] = {}
    for scenario in scenarios:
        path = scenario_path(cases_dir, scenario)
        write_private(path, "\n".join(scenario.lines) + "\n")
        case_paths[scenario.name] = path
    return prompt_paths, case_paths


def write_results(path: Path, results: list[dict[str, Any]]) -> None:
    text = "".join(
        json.dumps(result, ensure_ascii=False, sort_keys=True) + "\n"
        for result in results
    )
    write_private(path, text)


def resolve_binary(value: str) -> Path:
    path = Path(value).expanduser()
    if path.is_file():
        return path.resolve()
    found = shutil.which(value)
    if found is not None:
        return Path(found).resolve()
    raise EvalError(f"binary not found: {value}")


def positive_int(value: str) -> int:
    try:
        number = int(value)
    except ValueError:
        raise argparse.ArgumentTypeError("must be an integer") from None
    if number < 1:
        raise argparse.ArgumentTypeError("must be at least 1")
    return number


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Compare four speaking-policy cells with lilia replay probes. "
            "Each run is a fresh subprocess with an in-memory database."
        )
    )
    parser.add_argument("--binary", required=True, help="path to the lilia binary")
    parser.add_argument(
        "--config", required=True, help="base config JSON (with // comments)"
    )
    parser.add_argument("--cases", required=True, help="native replay probe JSONL")
    parser.add_argument(
        "--candidate-group-prompt", required=True, help="candidate group prompt"
    )
    parser.add_argument("--out", required=True, help="new or empty output directory")
    parser.add_argument(
        "--repeat", type=positive_int, default=1, help="runs per scenario and cell"
    )
    parser.add_argument(
        "--jobs",
        type=positive_int,
        default=4,
        help=f"parallel subprocesses (at most {MAX_JOBS})",
    )
    parser.add_argument(
        "--timeout",
        type=positive_int,
        default=180,
        help="seconds per subprocess",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="validate inputs and print the plan without running anything",
    )
    return parser


def run(args: argparse.Namespace) -> int:
    binary = resolve_binary(args.binary)
    config_path = Path(args.config).expanduser().resolve()
    cases_path = Path(args.cases).expanduser().resolve()
    candidate_path = Path(args.candidate_group_prompt).expanduser().resolve()
    out = Path(args.out).expanduser().resolve()
    if args.jobs > MAX_JOBS:
        raise EvalError(f"--jobs must be at most {MAX_JOBS}")

    ensure_output_dir(out, create=False)
    base_config = load_config(config_path)
    scenarios, cases_hash = load_cases(cases_path)

    template = read_text(PLANNER_TEMPLATE, "planner template")
    current = read_text(CURRENT_GROUP_PROMPT, "current group prompt")
    candidate = read_text(candidate_path, "candidate group prompt")
    composed = {
        "current": compose_prompt(template, current),
        "candidate": compose_prompt(template, candidate),
    }
    prompt_hashes = {
        "template": sha256_text(template),
        "current": sha256_text(current),
        "candidate": sha256_text(candidate),
        "composed_current": sha256_text(composed["current"]),
        "composed_candidate": sha256_text(composed["candidate"]),
    }

    cells = make_cells()
    runs = build_runs(cells, scenarios, args.repeat)
    manifest = build_manifest(
        config=base_config,
        scenarios=scenarios,
        cells=cells,
        runs=runs,
        repeat=args.repeat,
        timeout=args.timeout,
        jobs=args.jobs,
        binary_hash=sha256_file(binary),
        cases_hash=cases_hash,
        config_hash=sha256_file(config_path),
        prompt_hashes=prompt_hashes,
        dry_run=args.dry_run,
    )

    if args.dry_run:
        print(json.dumps(manifest, ensure_ascii=False, indent=2, sort_keys=True))
        return 0

    ensure_output_dir(out, create=True)
    write_json_private(out / "manifest.json", manifest)
    prompt_paths, case_paths = prepare_artifacts(out, scenarios, cells, composed)
    context = RunContext(
        out=out,
        binary=binary,
        base_config=base_config,
        case_paths=case_paths,
        prompt_paths=prompt_paths,
        timeout=args.timeout,
        runner=run_subprocess,
    )

    results: list[dict[str, Any]] = []
    workers = max(1, min(args.jobs, len(runs)))
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as executor:
        futures = {executor.submit(execute_run, run, context): run for run in runs}
        for index, future in enumerate(
            concurrent.futures.as_completed(futures), start=1
        ):
            run = futures[future]
            try:
                result = future.result()
            except Exception:  # noqa: BLE001 - keep a summary for every run
                result = _invalid_run(run, "internal runner error", 0.0)
            results.append(result)
            print(
                f"[progress] {index}/{len(runs)} cell={run.cell.name} "
                f"scenario={run.scenario.name!r} repeat={run.repeat} "
                f"status={result['status']}",
                flush=True,
            )

    results.sort(key=lambda item: item["order"])
    write_results(out / "results.jsonl", results)
    summary = aggregate_results(cells, scenarios, results)
    write_json_private(out / "summary.json", summary)

    for cell in cells:
        print(format_aggregate(cell.name, summary["cells"][cell.name]))
    print(format_aggregate("overall", summary["overall"]))
    invalid = summary["overall"]["invalid"]
    return 1 if invalid else 0


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return run(args)
    except EvalError as error:
        print(f"eval_speaking_policy: {error}", file=sys.stderr)
        return 2
    except OSError as error:
        print(
            f"eval_speaking_policy: I/O error ({error.strerror or 'unknown'})",
            file=sys.stderr,
        )
        return 2
    except Exception as error:  # noqa: BLE001 - never echo possibly sensitive data
        print(
            f"eval_speaking_policy: internal error ({type(error).__name__})",
            file=sys.stderr,
        )
        return 2


if __name__ == "__main__":
    sys.exit(main())
