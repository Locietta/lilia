#!/usr/bin/env python3
"""Upload this worktree to the bot host, build a release there and install it.

The build happens on the host itself under ~/services/lilia/src so the binary
links against that tree's Pixi environment. Installing never restarts the
running service unless --restart is given.
"""

from __future__ import annotations

import argparse
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

from test_remote_linux import git_output, worktree_files


def find_system_ssh() -> str:
    # Prefer Windows System32 OpenSSH when available
    system_ssh = (
        Path(os.environ.get("SystemRoot", "C:\\Windows"))
        / "System32"
        / "OpenSSH"
        / "ssh.exe"
    )
    if system_ssh.exists():
        return str(system_ssh)
    ssh = shutil.which("ssh")
    if ssh is not None:
        return ssh
    raise RuntimeError("system ssh was not found")


def find_system_tar() -> str:
    system_tar = (
        Path(os.environ.get("SystemRoot", "C:\\Windows")) / "System32" / "tar.exe"
    )
    if system_tar.exists():
        return str(system_tar)
    tar = shutil.which("tar")
    if tar is not None:
        return tar
    raise RuntimeError("tar executable was not found")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--host",
        default=os.environ.get("LILIA_DEPLOY_HOST", "cachy"),
        help="SSH host alias (default: cachy, or LILIA_DEPLOY_HOST)",
    )
    parser.add_argument(
        "--restart", action="store_true", help="restart lilia.service afterwards"
    )
    parser.add_argument(
        "--allow-dirty",
        action="store_true",
        help="deploy uncommitted changes (the version is marked -dirty)",
    )
    args = parser.parse_args()

    ssh_bin = find_system_ssh()
    tar_bin = find_system_tar()

    repo = Path(git_output(Path.cwd(), "rev-parse", "--show-toplevel").decode().strip())
    dirty = bool(
        git_output(repo, "status", "--porcelain=v1", "--untracked-files=normal")
    )
    if dirty and not args.allow_dirty:
        print(
            "deploy: the worktree has uncommitted changes (use --allow-dirty)",
            file=sys.stderr,
        )
        return 1
    commit = git_output(repo, "rev-parse", "HEAD").decode().strip()
    files = worktree_files(repo)
    incoming = f"services/lilia/incoming/{uuid.uuid4().hex}"

    print(
        f"Uploading {len(files)} files to {args.host}:{incoming} using system ssh",
        flush=True,
    )
    manifest_path: Path | None = None
    remote_created = False
    handed_off = False
    try:
        subprocess.run(
            [
                ssh_bin,
                "-o",
                "BatchMode=yes",
                args.host,
                f"mkdir -p -- {shlex.quote(incoming)}",
            ],
            check=True,
        )
        remote_created = True
        with tempfile.NamedTemporaryFile(
            prefix="lilia-deploy-", suffix=".files", delete=False
        ) as manifest:
            for file_path in files:
                manifest.write(file_path + b"\n")
            manifest_path = Path(manifest.name)

        tar_proc = subprocess.Popen(
            [tar_bin, "-czf", "-", "-T", str(manifest_path)],
            cwd=str(repo),
            stdout=subprocess.PIPE,
        )
        ssh_proc = subprocess.Popen(
            [
                ssh_bin,
                "-o",
                "BatchMode=yes",
                args.host,
                f"tar -xzf - -C {shlex.quote(incoming)}",
            ],
            stdin=tar_proc.stdout,
        )
        if tar_proc.stdout:
            tar_proc.stdout.close()
        ssh_proc.communicate()
        tar_rc = tar_proc.wait()
        if tar_rc != 0:
            raise RuntimeError(f"local tar archive failed with exit code {tar_rc}")
        if ssh_proc.returncode != 0:
            raise RuntimeError(
                f"tar upload failed with exit code {ssh_proc.returncode}"
            )

        remote_cmd = (
            f"bash {shlex.quote(incoming + '/scripts/deploy-remote.sh')} "
            f"{shlex.quote(incoming)} {shlex.quote(commit)} "
            f"{'1' if dirty else '0'} {'1' if args.restart else '0'}"
        )
        handed_off = True
        return subprocess.run(
            [ssh_bin, "-o", "BatchMode=yes", args.host, remote_cmd], check=False
        ).returncode
    finally:
        if manifest_path is not None:
            manifest_path.unlink(missing_ok=True)
        if remote_created and not handed_off:
            subprocess.run(
                [
                    ssh_bin,
                    "-o",
                    "BatchMode=yes",
                    args.host,
                    f"rm -rf -- {shlex.quote(incoming)}",
                ],
                check=False,
            )


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, RuntimeError, subprocess.CalledProcessError, ValueError) as error:
        print(f"deploy: {error}", file=sys.stderr)
        sys.exit(1)
