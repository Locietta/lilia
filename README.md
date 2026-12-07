# lilia

A QQ chat companion for a small group of friends. lilia talks to a OneBot 11
server (deployed with SnowLuma) over a loopback websocket, keeps a local SQLite log of the
chats it is allowed in, and answers through Anthropic-compatible or Google Gemini /
Vertex AI model endpoints (DeepSeek by default), with optional Gemini Decisions
pre-gating, background expression/slang learning, memory retrieval, and stickers.

Built with C++26 on the same toolchain as [liminal](https://github.com/Locietta/liminal):
GCC 16.2 from Pixi, xmake, and the [lighter](https://github.com/Locietta/lighter)
runtime as an xmake package (see [docs/dev/provenance.md](docs/dev/provenance.md)).
Set `LIGHTER_SOURCE_DIR` to build against a local lighter checkout.

## Build and test

```powershell
pixi run configure     # releasedbg
pixi run build
pixi run lint          # ruff + repo static checks
pixi run test-all      # lint + unit tests + end-to-end tests
pixi run test-remote-linux --host cachy            # same on Linux
pixi run test-remote-linux-sanitize --host cachy   # ASan/UBSan
```

## Run

```text
lilia [--config <path>] [--check-config] | --version | --help
lilia replay <log.jsonl> [--probe | --continue-at <n> [--free] | --learn-history] [--config <path>]
lilia replay --probe-db <db> [--limit <n>] [--labels <path>] [--config <path>]
lilia expressions [--check | --review | --drop <id>] [--config <path>]
lilia jargon [--set <term> <meaning> | --drop <term> | --classify-scope] [--config <path>]
lilia stickers [--retag [--gifs] [--max-pixels <n>] | --learn-usage] [--config <path>]
lilia retrieval [--labels <path>] [--config <path>]
lilia web-search <query> [--config <path>]
```

The default config path is `~/.config/lilia/config.json` (`%APPDATA%\lilia\config.json`
on Windows). Start from [deploy/config.example.json](deploy/config.example.json).
Secrets are written as `"$NAME"` and read from the environment; a literal secret
is only accepted when the file is private to its owner. Data (the database and
an optional `persona.md`) lives in `~/.local/share/lilia` unless `data_dir` says
otherwise.

In allowed groups, admins can send `/lilia status` and `/lilia reload` (reloads
`persona.md`).

## Deploy

`pixi run deploy-cachy` uploads the committed worktree to `~/services/lilia/src`
on the host, builds a release there, installs `~/services/lilia/bin/lilia-<commit>`,
points `bin/current` at it and installs [deploy/lilia.service](deploy/lilia.service)
as a systemd user unit. Add `--restart` to restart the running service.
