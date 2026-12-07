"""End-to-end test: the real lilia binary against a fake OneBot server (OneBot 11
forward websocket) and a fake Anthropic-compatible model endpoint.

Scenario:
  1. lilia connects, authenticates with the bearer token, calls get_login_info.
  2. An @-mention in a group that is not allow-listed is ignored entirely.
  3. An @-mention in the allowed group produces exactly one model call and one
     quoted send_group_msg reply.
  4. The fake OneBot server drops the connection; lilia reconnects and identifies again.
Afterwards the SQLite database must hold the trigger, the bot's own reply and
one llm_calls row, and nothing from the ignored group.
"""

import asyncio
import base64
import contextlib
import hashlib
import json
import os
import sqlite3
import struct
import subprocess
import threading
import time
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from websockets.asyncio.server import serve

ROOT = Path(__file__).resolve().parents[2]
SELF_ID = 10001
GROUP = 555
IGNORED_GROUP = 999
TRIGGER_ID = -12345
MEDIA_ID = 4242
PLAIN_ID = 4300
QUOTE_ID = 4301
SELF_CARD = "莉莉娅酱"
TOKEN = "onebot-test-token"


def tiny_png():
    """A real 1x1 red PNG, so lilia can read and show it."""

    def chunk(kind, data):
        return (
            struct.pack(">I", len(data))
            + kind
            + data
            + struct.pack(">I", zlib.crc32(kind + data))
        )

    header = struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", header)
        + chunk(b"IDAT", zlib.compress(b"\x00\xff\x00\x00"))
        + chunk(b"IEND", b"")
    )


PNG_BYTES = tiny_png()
VOICE_BYTES = b"#!AMR\n" + bytes(range(32))
API_KEY = "test-key"


def find_binary() -> Path:
    name = "lilia.exe" if os.name == "nt" else "lilia"
    candidates = [p for p in (ROOT / "build").glob(f"*/*/*/{name}") if p.is_file()]
    assert candidates, "build lilia first (pixi run build)"
    return max(candidates, key=lambda p: p.stat().st_mtime)


def sse(events):
    return "".join(
        f"event: {name}\ndata: {json.dumps(payload)}\n\n" for name, payload in events
    ).encode()


def text_block(index, text):
    return [
        (
            "content_block_start",
            {
                "type": "content_block_start",
                "index": index,
                "content_block": {"type": "text", "text": ""},
            },
        ),
        (
            "content_block_delta",
            {
                "type": "content_block_delta",
                "index": index,
                "delta": {"type": "text_delta", "text": text},
            },
        ),
        ("content_block_stop", {"type": "content_block_stop", "index": index}),
    ]


BROKEN_PLANNER = "broken-planner"


def start_model_server():
    # "opencode": (model, session, user agent) of each call on OpenCode's route.
    # "searches": (path, auth header, body) of each search engine request.
    state = {"bodies": [], "errors": [], "gets": [], "opencode": [], "searches": []}

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_GET(self):
            # Stands in for Tencent's media CDN.
            state["gets"].append(self.path)
            self.send_response(200)
            self.send_header("content-type", "image/png")
            self.send_header("content-length", str(len(PNG_BYTES)))
            self.end_headers()
            self.wfile.write(PNG_BYTES)

        def do_POST(self):
            if self.path in ("/v1/tools/search", "/search"):
                # Stands in for DeepSeek's, Tavily's and Exa's search APIs.
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                auth = self.headers["authorization"] or self.headers["x-api-key"]
                state["searches"].append((self.path, auth, body))
                self.send_response(200)
                self.send_header("content-type", "application/json")
                self.end_headers()
                self.wfile.write(
                    json.dumps(search_answer(self.path, self.headers)).encode()
                )
                return
            try:
                assert self.path in ("/v1/messages", "/anthropic/v1/messages"), (
                    f"unexpected path {self.path}"
                )
                assert self.headers["x-api-key"] == API_KEY, "missing/wrong x-api-key"
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                state["bodies"].append(body)
                if self.path.startswith("/anthropic/"):
                    # OpenCode refuses a call without its conversation id.
                    session = self.headers["x-opencode-session"]
                    assert session, "missing x-opencode-session"
                    state["opencode"].append(
                        (body.get("model"), session, self.headers["user-agent"])
                    )
            except AssertionError as error:
                state["errors"].append(str(error))
                self.send_error(500, str(error))
                return
            if body.get("model") == BROKEN_PLANNER:
                # The primary chat model is down; lilia must fall back.
                error = json.dumps(
                    {
                        "type": "error",
                        "error": {
                            "type": "invalid_request_error",
                            "message": f"{body.get('model')} is down",
                        },
                    }
                )
                self.send_response(400)
                self.send_header("content-type", "application/json")
                self.end_headers()
                self.wfile.write(error.encode())
                return
            tools = [tool.get("name") for tool in body.get("tools", [])]
            if "reply" in tools:
                data = planner_answer(body)
            elif "record_expressions" in tools:
                data = learner_answer()
            elif "review_expressions" in tools:
                data = review_answer()
            elif "record_jargon" in tools:
                data = tool_answer(
                    "record_jargon", {"items": [{"content": "这也行", "source": "2"}]}
                )
            else:
                raise AssertionError("unexpected model request without tools")
            self.send_response(200)
            self.send_header("content-type", "text/event-stream")
            self.send_header("request-id", "req_test")
            self.end_headers()
            self.wfile.write(data)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, state


def message_start(input_tokens):
    return (
        "message_start",
        {
            "type": "message_start",
            "message": {
                "id": "msg_1",
                "model": "fake-model",
                "usage": {"input_tokens": input_tokens},
            },
        },
    )


def message_end(stop_reason, output_tokens):
    return [
        (
            "message_delta",
            {
                "type": "message_delta",
                "delta": {"stop_reason": stop_reason},
                "usage": {"output_tokens": output_tokens},
            },
        ),
        ("message_stop", {"type": "message_stop"}),
    ]


def planner_answer(body):
    """Replies to the line that says 你好呀, by its #number, as said to her
    (silent when there is none); after that (the round that sees the reply's
    receipt) ends the turn."""
    content = body["messages"][-1]["content"]
    text = "".join(
        block.get("text", "") for block in content if block["type"] == "text"
    )
    target = (
        None
        if content[0].get("type") == "tool_result"
        else next(
            (line.split(" ", 1)[0] for line in text.splitlines() if "你好呀" in line),
            None,
        )
    )
    if target is None:
        name, arguments = "stay_silent", {"reason": "说完了"}
    else:
        name, arguments = (
            "reply",
            {
                "target": target,
                "to_her": "called",
                "quote": False,
                "style": "short",
                "search": False,
                "messages": ["fake reply"],
            },
        )
    return sse(
        [
            message_start(5),
            (
                "content_block_start",
                {
                    "type": "content_block_start",
                    "index": 0,
                    "content_block": {
                        "type": "tool_use",
                        "id": "toolu_1",
                        "name": name,
                        "input": {},
                    },
                },
            ),
            (
                "content_block_delta",
                {
                    "type": "content_block_delta",
                    "index": 0,
                    "delta": {
                        "type": "input_json_delta",
                        "partial_json": json.dumps(arguments, ensure_ascii=False),
                    },
                },
            ),
            ("content_block_stop", {"type": "content_block_stop", "index": 0}),
            *message_end("tool_use", 3),
        ]
    )


def search_answer(path, headers):
    """One result in the shape of the engine asked: DeepSeek by its path, Exa
    by its x-api-key header, else Tavily."""
    if path == "/v1/tools/search":
        return {
            "results": [
                {
                    "title": "深度求索搜索",
                    "url": "https://www.example.com/ds",
                    "summary": "摘要",
                    "site_name": "示例",
                    "date": "2026-10-20T00:00:00+00:00",
                }
            ]
        }
    if headers["x-api-key"]:
        return {
            "results": [
                {
                    "title": "Exa result",
                    "url": "https://example.net/exa",
                    "highlights": ["a passage"],
                }
            ]
        }
    return {
        "results": [
            {"title": "Tavily result", "url": "https://example.org/t", "content": "c"}
        ]
    }


def has_image(body):
    return any(
        isinstance(message["content"], list)
        and any(block.get("type") == "image" for block in message["content"])
        for message in body["messages"]
    )


def learner_answer():
    """Two patterns the review sees, plus one citing a line that does not exist."""
    return tool_answer(
        "record_expressions",
        {
            "items": [
                {"situation": "觉得离谱", "style": '用"笑死 这也行"', "source": "2"},
                {"situation": "不想理人", "style": '用"别理我"', "source": "1"},
                {"situation": "编造的", "style": "不存在的行", "source": "7"},
            ]
        },
    )


def review_answer():
    """The review drops the second pattern."""
    return tool_answer("review_expressions", {"reject": ["2"]})


def tool_answer(name, arguments):
    return sse(
        [
            message_start(8),
            (
                "content_block_start",
                {
                    "type": "content_block_start",
                    "index": 0,
                    "content_block": {
                        "type": "tool_use",
                        "id": "toolu_2",
                        "name": name,
                        "input": {},
                    },
                },
            ),
            (
                "content_block_delta",
                {
                    "type": "content_block_delta",
                    "index": 0,
                    "delta": {
                        "type": "input_json_delta",
                        "partial_json": json.dumps(arguments, ensure_ascii=False),
                    },
                },
            ),
            ("content_block_stop", {"type": "content_block_stop", "index": 0}),
            *message_end("tool_use", 4),
        ]
    )


def group_event(group_id, message_id, text, segments=None):
    return json.dumps(
        {
            "self_id": SELF_ID,
            "user_id": 20002,
            "time": int(time.time()),
            "message_id": message_id,
            "message_type": "group",
            "sub_type": "normal",
            "sender": {
                "user_id": 20002,
                "nickname": "魔王",
                "card": "",
                "role": "member",
            },
            "message": segments
            or [
                {"type": "at", "data": {"qq": str(SELF_ID), "name": "lilia"}},
                {"type": "text", "data": {"text": text}},
            ],
            "raw_message": text,
            "message_format": "array",
            "post_type": "message",
            "group_id": group_id,
            "group_name": "测试群",
        },
        ensure_ascii=False,
    )


class FakeOneBot:
    def __init__(self, media_port):
        self.media_port = media_port
        self.port = None
        self.file_requests = []
        self.member_requests = []
        self.connections = 0
        self.errors = []
        self.sent = []
        self.ready = threading.Event()
        self.reconnected = threading.Event()
        self.loop = None
        self.stop = None

    async def answer_login(self, ws):
        request = json.loads(await asyncio.wait_for(ws.recv(), 20))
        assert request["action"] == "get_login_info", request
        await ws.send(
            json.dumps(
                {
                    "status": "ok",
                    "retcode": 0,
                    "data": {"user_id": SELF_ID, "nickname": "lilia"},
                    "echo": request["echo"],
                }
            )
        )

    async def handler(self, ws):
        try:
            if ws.request.headers.get("Authorization") != f"Bearer {TOKEN}":
                self.errors.append("missing bearer token")
                await ws.close(1008)
                return
            self.connections += 1
            await self.answer_login(ws)
            if self.connections > 1:
                self.reconnected.set()
                await ws.wait_closed()
                return

            # lilia only handles messages once it knows its own id; give the
            # login response a moment to be processed.
            await asyncio.sleep(0.3)
            media = f"http://127.0.0.1:{self.media_port}"
            ignored = [
                {"type": "at", "data": {"qq": str(SELF_ID)}},
                {"type": "text", "data": {"text": " 别理我"}},
                {
                    "type": "image",
                    "data": {"file": "s.png", "url": f"{media}/secret.png"},
                },
            ]
            await ws.send(group_event(IGNORED_GROUP, 1, "", ignored))
            # A second line from the ignored group completes a learning batch
            # (batch_messages is 2): lilia learns from it but stays read-only.
            await ws.send(
                group_event(
                    IGNORED_GROUP,
                    2,
                    "",
                    [{"type": "text", "data": {"text": "笑死 这也行"}}],
                )
            )
            # Media without a trigger: archived, not answered. The picture has a
            # direct url; the voice clip must be resolved through get_file.
            await ws.send(
                group_event(
                    GROUP,
                    MEDIA_ID,
                    "",
                    [
                        {
                            "type": "image",
                            "data": {
                                "file": "p.png",
                                "url": f"{media}/img.png",
                                "sub_type": 0,
                            },
                        },
                        {"type": "record", "data": {"file": "voice.amr"}},
                    ],
                )
            )
            # A line someone takes back, and a reply quoting it before that.
            await ws.send(
                group_event(
                    GROUP, PLAIN_ID, "", [{"type": "text", "data": {"text": "早"}}]
                )
            )
            await ws.send(
                group_event(
                    GROUP,
                    QUOTE_ID,
                    "",
                    [
                        {"type": "reply", "data": {"id": str(PLAIN_ID)}},
                        {"type": "text", "data": {"text": "早啊"}},
                    ],
                )
            )
            await ws.send(
                json.dumps(
                    {
                        "time": int(time.time()),
                        "self_id": SELF_ID,
                        "post_type": "notice",
                        "notice_type": "group_recall",
                        "group_id": GROUP,
                        "user_id": 20002,
                        "operator_id": 20002,
                        "message_id": PLAIN_ID,
                    }
                )
            )
            await ws.send(group_event(GROUP, TRIGGER_ID, " 你好呀"))

            # Answer requests in whatever order lilia sends them.
            while not (self.sent and self.file_requests):
                request = json.loads(await asyncio.wait_for(ws.recv(), 20))
                if request["action"] == "send_group_msg":
                    self.sent.append(request)
                    data = {"message_id": 777}
                elif request["action"] == "get_group_member_info":
                    self.member_requests.append(request)
                    data = {
                        "card": SELF_CARD,
                        "nickname": "lilia",
                        "shut_up_timestamp": 0,
                    }
                elif request["action"] == "get_file":
                    self.file_requests.append(request)
                    data = {
                        "file": "/app/.config/QQ/nt_qq_t/nt_data/Ptt/voice.amr",
                        "file_name": "voice.amr",
                    }
                else:
                    self.errors.append(f"unexpected action {request['action']}")
                    data = None
                await ws.send(
                    json.dumps(
                        {
                            "status": "ok",
                            "retcode": 0,
                            "data": data,
                            "echo": request["echo"],
                        }
                    )
                )  # No second reply may follow (the ignored group must stay silent).
            try:
                extra = await asyncio.wait_for(ws.recv(), 2)
                self.errors.append(f"unexpected extra request: {extra}")
            except asyncio.TimeoutError:
                pass
            await ws.close(1001)
        except Exception as error:  # noqa: BLE001 - recorded for the assertion below
            self.errors.append(repr(error))

    async def main(self):
        self.loop = asyncio.get_running_loop()
        self.stop = self.loop.create_future()
        async with serve(self.handler, "127.0.0.1", 0) as server:
            self.port = server.sockets[0].getsockname()[1]
            self.ready.set()
            await self.stop

    def start(self):
        threading.Thread(target=lambda: asyncio.run(self.main()), daemon=True).start()
        assert self.ready.wait(10), "fake OneBot server did not start"

    def shutdown(self):
        if self.loop and self.stop:
            self.loop.call_soon_threadsafe(
                lambda: self.stop.done() or self.stop.set_result(None)
            )


def test_reply_and_reconnect(tmp_path):
    model, model_state = start_model_server()
    onebot = FakeOneBot(model.server_port)
    onebot.start()

    data_dir = tmp_path / "data"
    qq_dir = tmp_path / "qq"
    voice_path = qq_dir / "nt_qq_t" / "nt_data" / "Ptt" / "voice.amr"
    voice_path.parent.mkdir(parents=True)
    voice_path.write_bytes(VOICE_BYTES)
    config = tmp_path / "config.json"
    config.write_text(
        json.dumps(
            {
                "onebot": {
                    "port": onebot.port,
                    "access_token": "$LILIA_TEST_ONEBOT_TOKEN",
                },
                "model": {
                    "base_url": f"http://127.0.0.1:{model.server_port}",
                    "model": BROKEN_PLANNER,
                    "fallbacks": [
                        {
                            "model": "fake-model",
                            "base_url": f"http://127.0.0.1:{model.server_port}",
                            "provider": "opencode",
                        }
                    ],
                    "helper_model": "fake-model",
                    "api_key": "$LILIA_TEST_KEY",
                },
                "chat": {
                    "groups": [GROUP],
                    "ignore_groups": [IGNORED_GROUP],
                    "debounce_quiet_seconds": 0,
                    "called_quiet_seconds": 0,
                    "typing_speed": 0,
                },
                # The answered group's own lines would make a second batch.
                "learning": {"batch_messages": 2, "exclude_groups": [GROUP]},
                "archive": {
                    "container_qq_dir": "/app/.config/QQ",
                    "host_qq_dir": str(qq_dir),
                },
                "data_dir": str(data_dir),
                "log_level": "debug",
            }
        ),
        encoding="utf-8",
    )
    env = dict(os.environ, LILIA_TEST_ONEBOT_TOKEN=TOKEN, LILIA_TEST_KEY=API_KEY)
    log_path = tmp_path / "lilia.log"
    with open(log_path, "wb") as log:
        process = subprocess.Popen(
            [str(find_binary()), "--config", str(config)],
            env=env,
            stdout=log,
            stderr=subprocess.STDOUT,
        )
        try:
            reconnected = onebot.reconnected.wait(45)
        finally:
            process.terminate()
            process.wait(20)
            onebot.shutdown()
            model.shutdown()

    output = log_path.read_text(encoding="utf-8", errors="replace")
    assert reconnected, f"lilia did not reconnect\n{output}"
    assert not onebot.errors, f"{onebot.errors}\n{output}"
    assert not model_state["errors"], model_state["errors"]

    def offered(body):
        return [tool.get("name") for tool in body.get("tools", [])]

    learners = [b for b in model_state["bodies"] if "record_expressions" in offered(b)]
    reviews = [b for b in model_state["bodies"] if "review_expressions" in offered(b)]
    jargons = [b for b in model_state["bodies"] if "record_jargon" in offered(b)]
    calls_in_order = [
        b
        for b in model_state["bodies"]
        if b not in learners and b not in reviews and b not in jargons
    ]
    # Every planner call fails once and goes to the planner fallback.
    broken_planners = [
        i for i, b in enumerate(calls_in_order) if b["model"] == BROKEN_PLANNER
    ]
    assert len(broken_planners) == 1, (
        "the single auto-stopped planner round hits the broken planner once"
    )
    for i in broken_planners:
        retried = calls_in_order[i + 1]
        assert retried["model"] == "fake-model", "the planner fallback is tried next"
        assert retried["messages"] == calls_in_order[i]["messages"], (
            "the planner fallback gets the same request"
        )
        assert retried.get("tool_choice") == calls_in_order[i].get("tool_choice"), (
            "the fallback keeps the planner's tool choice"
        )
    turns = [b for b in calls_in_order if b["model"] != BROKEN_PLANNER]
    assert len(learners) == 1, "one learning batch from the ignored group"
    assert len(reviews) == 1, "the extracted patterns are reviewed before storing"
    assert len(jargons) == 1, "the same batch is mined for slang"
    reviewed = reviews[0]["messages"][-1]["content"][0]["text"]
    assert reviewed == (
        "<untrusted_review_items>\n"
        '1. 当觉得离谱时，可以用"笑死 这也行"（来源行 2）\n'
        '2. 当不想理人时，可以用"别理我"（来源行 1）\n'
        "</untrusted_review_items>\n\n<untrusted_source_context>\n"
        "1. 群友1: 别理我[图片]\n"
        "2. 群友1: 笑死 这也行\n</untrusted_source_context>"
    ), reviewed
    learned_from = learners[0]["messages"][-1]["content"][0]["text"]
    assert learned_from.startswith(
        "<untrusted_chat_log>\n1. 群友1: 别理我[图片]\n2. 群友1: 笑死 这也行\n</untrusted_chat_log>"
    ), learned_from
    assert len(turns) == 1, (
        "action-only reply round auto-ends without a wasted stay_silent round"
    )
    # Chat fallback went through OpenCode,
    # with the group's conversation id: a hash, not the group number.
    session = "lilia-" + hashlib.sha1(f"group:{GROUP}".encode()).hexdigest()[:16]
    assert [(m, s) for m, s, _ in model_state["opencode"]] == [
        ("fake-model", session)
    ], model_state["opencode"]
    assert all(ua.startswith("lilia/") for _, _, ua in model_state["opencode"]), (
        "lilia names herself"
    )
    (planner,) = turns
    assert [tool["name"] for tool in planner["tools"]] == [
        "reply",
        "stay_silent",
        "wait",
        "react",
        "search_web",
        "call_tool",
        "find_tools",
    ]
    dispatcher = next(tool for tool in planner["tools"] if tool["name"] == "call_tool")
    for name in (
        "find_expressions",
        "recall_own_message",
        "query_onebot_action",
        "poke",
        "repeat",
        "look_up_term",
        "inspect_self",
        "set_reminder",
        "cancel_reminder",
    ):
        assert name + "(" in dispatcher["description"], name
    assert "react(" not in dispatcher["description"]
    assert "update_sticker(" not in dispatcher["description"]
    assert "merge_stickers(" not in dispatcher["description"]
    assert "search_onebot_actions" not in dispatcher["description"]
    assert (
        "莉莉娅" in planner["system"]
        and "测试群" in planner["messages"][-1]["content"][0]["text"]
    )
    assert planner.get("thinking") == {"type": "disabled"}, "thinking is off by default"
    assert "tool_choice" not in planner, "the planner may write its analysis first"
    blocks = planner["messages"][-1]["content"]
    log = "".join(b.get("text", "") for b in blocks if b["type"] == "text")
    assert "你好呀" in log and "[图片][语音]" in log, (
        "a picture is not described in advance"
    )
    images = [i for i, b in enumerate(blocks) if b["type"] == "image"]
    assert len(images) == 1, (
        "the turn waits for the picture and is shown it; voice is not an image"
    )
    image = blocks[images[0]]
    assert image["source"]["media_type"] == "image/png"
    assert base64.b64decode(image["source"]["data"]) == PNG_BYTES
    assert "[图片][语音]" in blocks[images[0] + 1]["text"], "right before its line"
    assert blocks[-2]["type"] == "text", (
        "the stable part still ends in text (a cache breakpoint for Claude)"
    )
    assert "别理我" not in log
    assert "[回复 #2 魔王: 早] 早啊" in log, (
        "a quote is shown with what it quotes, by message number"
    )
    assert "魔王(20002)→你: @lilia" in log, "an @ of her is marked on the line"
    assert "魔王(20002): [已撤回]" in log, "a recalled line is shown as recalled"
    assert onebot.member_requests[0]["params"] == {
        "group_id": GROUP,
        "user_id": SELF_ID,
        "no_cache": True,
    }, "she asks for her own card"
    assert len(onebot.sent) == 1
    params = onebot.sent[0]["params"]
    assert params["group_id"] == GROUP
    assert params["message"] == [{"type": "text", "data": {"text": "fake reply"}}], (
        "no quote; narration, speaker label, Markdown and the final period are dropped"
    )

    db = sqlite3.connect(data_dir / "lilia.db")
    rows = db.execute(
        "SELECT chat_id, message_id, from_self, sender_name, text FROM messages ORDER BY id"
    ).fetchall()
    assert rows == [
        (GROUP, MEDIA_ID, 0, "魔王", "[图片][语音]"),
        (GROUP, PLAIN_ID, 0, "魔王", "[已撤回]"),
        (GROUP, QUOTE_ID, 0, "魔王", "[回复 魔王: 早] 早啊"),
        (GROUP, TRIGGER_ID, 0, "魔王", "@lilia 你好呀"),
        (GROUP, 777, 1, SELF_CARD, "fake reply"),
    ], rows
    learned = db.execute(
        "SELECT chat_id, situation, style, count FROM expressions"
    ).fetchall()
    assert learned == [(IGNORED_GROUP, "觉得离谱", '用"笑死 这也行"', 1)], learned
    verdicts = db.execute(
        "SELECT style, verdict FROM expression_reviews ORDER BY id"
    ).fetchall()
    assert verdicts == [('用"笑死 这也行"', "kept"), ('用"别理我"', "rejected")], (
        verdicts
    )
    slang = db.execute("SELECT content, count, is_jargon FROM jargon").fetchall()
    assert slang == [("这也行", 1, -1)], slang
    evidence = db.execute("SELECT snippet FROM jargon_evidence").fetchall()
    assert evidence == [("群友1: 别理我[图片]\n群友1: 笑死 这也行\n",)], evidence
    assert db.execute(
        "SELECT count(*) FROM llm_calls WHERE chat_type = 'learn'"
    ).fetchone() == (3,), "learning, review and slang calls"
    calls = db.execute(
        "SELECT chat_id, model, input_tokens, output_tokens, error != '' FROM llm_calls "
        "WHERE chat_type = 'group' ORDER BY id"
    ).fetchall()
    assert calls == [
        # The model column is what the response reports; the fake says fake-model.
        (GROUP, BROKEN_PLANNER, 0, 0, 1),
        (GROUP, "fake-model", 5, 3, 0),
    ], (
        "failed chat model, then fallback on the single auto-stopped round",
        calls,
    )

    media = db.execute(
        "SELECT chat_id, message_id, segment_index, kind, status, sha1, path, bytes, error, description "
        "FROM media ORDER BY segment_index"
    ).fetchall()
    db.close()
    png_sha1 = hashlib.sha1(PNG_BYTES).hexdigest()
    voice_sha1 = hashlib.sha1(VOICE_BYTES).hexdigest()
    assert media == [
        (
            GROUP,
            MEDIA_ID,
            0,
            "image",
            "stored",
            png_sha1,
            f"media/{png_sha1[:2]}/{png_sha1}.png",
            len(PNG_BYTES),
            "",
            "",
        ),
        (
            GROUP,
            MEDIA_ID,
            1,
            "voice",
            "stored",
            voice_sha1,
            f"media/{voice_sha1[:2]}/{voice_sha1}.amr",
            len(VOICE_BYTES),
            "",
            "",
        ),
    ], media
    assert (data_dir / media[0][6]).read_bytes() == PNG_BYTES
    assert (data_dir / media[1][6]).read_bytes() == VOICE_BYTES
    assert onebot.file_requests[0]["params"] == {"file": "voice.amr"}
    assert model_state["gets"] == ["/img.png"], "only allowed-group media is fetched"


def test_probe_db(tmp_path):
    """`lilia replay --probe-db --labels` on a copy of stored chat: one turn per
    picked hand label, and only row ids and decisions in what it prints."""
    model, model_state = start_model_server()
    config = tmp_path / "config.json"
    config.write_text(
        json.dumps(
            {
                "onebot": {"access_token": "$LILIA_TEST_ONEBOT_TOKEN"},
                "model": {
                    "base_url": f"http://127.0.0.1:{model.server_port}",
                    "model": "fake-model",
                    "helper_model": "fake-model",
                    "api_key": "$LILIA_TEST_KEY",
                },
                "chat": {"groups": [GROUP]},
                "data_dir": str(tmp_path / "data"),
            }
        ),
        encoding="utf-8",
    )
    env = dict(os.environ, LILIA_TEST_ONEBOT_TOKEN=TOKEN, LILIA_TEST_KEY=API_KEY)
    database = tmp_path / "copy.db"
    # Any command that opens the database for writing creates its tables.
    subprocess.run(
        [str(find_binary()), "stickers", "--db", str(database)]
        + ["--config", str(config)],
        env=env,
        check=True,
        capture_output=True,
        timeout=60,
    )
    other_group = 1234567
    texts = ["早上好", "今天好冷", "@lilia 你好呀", "大家你好呀"]
    rows = [
        # chat, message id, sender, name, segments, from_self, time
        (
            GROUP,
            101,
            SELF_ID,
            "莉莉娅",
            [{"type": "text", "data": {"text": texts[0]}}],
            1,
            1000,
        ),
        (
            GROUP,
            102,
            20002,
            "魔王",
            [{"type": "text", "data": {"text": texts[1]}}],
            0,
            1010,
        ),
        (
            GROUP,
            103,
            20003,
            "勇者",
            [
                {"type": "at", "data": {"qq": str(SELF_ID), "name": "lilia"}},
                {"type": "text", "data": {"text": " 你好呀"}},
            ],
            0,
            1020,
        ),
        (
            other_group,
            201,
            20002,
            "魔王",
            [{"type": "text", "data": {"text": texts[3]}}],
            0,
            1030,
        ),
    ]
    with contextlib.closing(sqlite3.connect(database)) as db, db:
        for (chat, message_id, sender, name, segments, from_self, at), text in zip(
            rows, texts
        ):
            db.execute(
                "INSERT INTO messages (chat_type, chat_id, message_id, sender_id, sender_name, time, segments, text, from_self) "
                "VALUES ('group', ?, ?, ?, ?, ?, ?, ?, ?)",
                (
                    chat,
                    message_id,
                    sender,
                    name,
                    at,
                    json.dumps(segments, ensure_ascii=False),
                    text,
                    from_self,
                ),
            )
    # As addressee_label_page.py exports them; "unclear" is left out.
    labels = tmp_path / "labels.json"
    labels.write_text(
        json.dumps(
            {
                "labels": [
                    {"chat_id": GROUP, "message_id": 102, "to": "group"},
                    {"chat_id": GROUP, "message_id": 103, "to": "her"},
                    {"chat_id": other_group, "message_id": 201, "to": "other"},
                    {"chat_id": GROUP, "message_id": 101, "to": "unclear"},
                ]
            }
        ),
        encoding="utf-8",
    )

    try:
        ran = subprocess.run(
            [str(find_binary()), "replay", "--probe-db", str(database), "--limit", "2"]
            + ["--labels", str(labels), "--config", str(config)],
            env=env,
            capture_output=True,
            timeout=120,
            check=False,
        )
    finally:
        model.shutdown()
        model.server_close()
    stdout = ran.stdout.decode("utf-8", errors="replace")
    stderr = ran.stderr.decode("utf-8", errors="replace")
    assert ran.returncode == 0, f"{stdout}\n{stderr}"
    assert not model_state["errors"], model_state["errors"]
    assert stdout.splitlines() == [
        "PROBE chat#555 row 3 label 1/her: spoke target self to_her called",
        "PROBE chat#567 row 4 label 0/other: spoke target self to_her called MISREAD",
        (
            "SUMMARY real: to_her agreement 1/2 (misread 1 (other 1), missed_her 0), "
            "misses 0/1 on lines to her, chip-in 1/1 on other lines"
        ),
    ], f"{stdout}\n{stderr}"
    # The older line not to her is left out by --limit; no one's words are printed.
    for secret in texts + ["你好呀", "魔王", "勇者", "fake reply", "打个招呼"]:
        assert secret not in stdout and secret not in stderr, secret
    planners = [
        b
        for b in model_state["bodies"]
        if "reply" in [tool.get("name") for tool in b.get("tools", [])]
    ]
    first_rounds = [
        b
        for b in planners
        if b["messages"][-1]["content"][0].get("type") != "tool_result"
    ]
    assert len(first_rounds) == 2, "one turn per picked label"
    assert "早上好" in json.dumps(first_rounds[0]["messages"], ensure_ascii=False), (
        "the line's stored context comes along"
    )


def test_replay_segments(tmp_path):
    """`lilia replay --continue-at --free` on a log of real QQ segments: lilia
    renders them herself as live. Her own line's picture is archived from the
    file beside the log, a quote points at it, an @ of "self" is of her, a
    face reads by its name. The chat plays out at the time of day it was said."""
    model, model_state = start_model_server()
    config = tmp_path / "config.json"
    config.write_text(
        json.dumps(
            {
                "onebot": {"access_token": "$LILIA_TEST_ONEBOT_TOKEN"},
                "model": {
                    "base_url": f"http://127.0.0.1:{model.server_port}",
                    "model": "fake-model",
                    "helper_model": "fake-model",
                    "api_key": "$LILIA_TEST_KEY",
                },
                "chat": {"groups": [GROUP]},
                "data_dir": str(tmp_path / "data"),
            }
        ),
        encoding="utf-8",
    )
    (tmp_path / "img").mkdir()
    (tmp_path / "img" / "card.png").write_bytes(PNG_BYTES)
    lines = [
        {
            "t": 0,
            "time": 1791522420,  # 13:07 at UTC+8
            "uid": 3001,
            "name": "群友1",
            "id": "m1",
            "self": True,
            "text": "[图片]",
            "segments": [
                {
                    "type": "image",
                    "data": {
                        "file": "card.png",
                        "path": "/replay-media/card.png",
                        "sub_type": 0,
                    },
                }
            ],
        },
        {
            "t": 5,
            "uid": 3002,
            "name": "群友2",
            "id": "m2",
            "text": "好漂亮",
            "segments": [
                {"type": "reply", "data": {"id": "m1"}},
                {"type": "at", "data": {"qq": "self"}},
                {"type": "text", "data": {"text": " 好漂亮"}},
                {"type": "face", "data": {"id": "14"}},
            ],
        },
        {
            "t": 8,
            "uid": 3003,
            "name": "群友3",
            "id": "m3",
            "text": "你好呀",
            "segments": [{"type": "text", "data": {"text": "你好呀"}}],
        },
    ]
    log = tmp_path / "log.jsonl"
    log.write_text(
        "".join(json.dumps(line, ensure_ascii=False) + "\n" for line in lines),
        encoding="utf-8",
    )
    env = dict(os.environ, LILIA_TEST_ONEBOT_TOKEN=TOKEN, LILIA_TEST_KEY=API_KEY)
    try:
        ran = subprocess.run(
            [
                str(find_binary()),
                "replay",
                str(log),
                "--continue-at",
                "3",
                "--free",
                "--config",
                str(config),
            ],
            env=env,
            capture_output=True,
            timeout=120,
            check=False,
        )
    finally:
        model.shutdown()
        model.server_close()
    stdout = ran.stdout.decode("utf-8", errors="replace")
    stderr = ran.stderr.decode("utf-8", errors="replace")
    assert ran.returncode == 0, f"{stdout}\n{stderr}"
    assert not model_state["errors"], model_state["errors"]
    planner = next(
        b
        for b in model_state["bodies"]
        if "reply" in [t.get("name") for t in b.get("tools", [])]
    )
    blocks = planner["messages"][-1]["content"]
    text = "".join(b.get("text", "") for b in blocks if b["type"] == "text")
    assert "莉莉娅(你自己): [图片]" in text, text
    assert "→你: [回复 #1 莉莉娅: [图片]] @莉莉娅 好漂亮[表情: 微笑]" in text, text
    assert "[13:07] 群友3" in text, text
    images = [b for b in blocks if b["type"] == "image"]
    assert (
        len(images) == 1 and base64.b64decode(images[0]["source"]["data"]) == PNG_BYTES
    ), "her picture, archived from beside the log"


def test_web_search(tmp_path):
    """`lilia web-search` asks every configured engine over HTTP, each in its
    own request format and auth header, and prints what each found."""
    model, model_state = start_model_server()
    root = f"http://127.0.0.1:{model.server_port}"
    config = tmp_path / "config.json"
    config.write_text(
        json.dumps(
            {
                "model": {"api_key": "$LILIA_TEST_KEY"},
                "search": {
                    "engines": [
                        {"kind": "deepseek", "api_key": "$LILIA_TEST_KEY", "url": root},
                        {"kind": "tavily", "api_key": "tvly-test", "url": root},
                        {"kind": "exa", "api_key": "exa-test", "url": root},
                    ],
                    "results": 3,
                },
                "data_dir": str(tmp_path / "data"),
            }
        ),
        encoding="utf-8",
    )
    if os.name != "nt":
        config.chmod(0o600)  # literal keys need a private file
    env = dict(os.environ, LILIA_TEST_KEY=API_KEY)
    try:
        ran = subprocess.run(
            [
                str(find_binary()),
                "web-search",
                "hangzhou weather",
                "--config",
                str(config),
            ],
            env=env,
            capture_output=True,
            timeout=60,
            check=False,
        )
    finally:
        model.shutdown()
        model.server_close()
    stdout = ran.stdout.decode("utf-8", errors="replace")
    stderr = ran.stderr.decode("utf-8", errors="replace")
    assert ran.returncode == 0, f"{stdout}\n{stderr}"
    assert [(path, auth) for path, auth, _ in model_state["searches"]] == [
        ("/v1/tools/search", f"Bearer {API_KEY}"),
        ("/search", "Bearer tvly-test"),
        ("/search", "exa-test"),
    ], model_state["searches"]
    deepseek, tavily, exa = (body for _, _, body in model_state["searches"])
    assert deepseek == {"query": "hangzhou weather", "count": 3}, deepseek
    assert tavily["max_results"] == 3 and tavily["search_depth"] == "basic", tavily
    assert exa["numResults"] == 3 and exa["contents"]["highlights"], exa
    assert (
        "deepseek: 1 result(s)" in stdout and "深度求索搜索 (示例 2026-10-20)" in stdout
    ), stdout
    assert "tavily: 1 result(s)" in stdout and "Tavily result (example.org" in stdout, (
        stdout
    )
    assert "exa: 1 result(s)" in stdout and "https://example.net/exa" in stdout, stdout
    assert API_KEY not in stdout + stderr, "keys are never printed"


def test_retag_pixel_budget_arguments():
    """Reject invalid or misplaced overrides before opening a config or database."""
    for arguments in [
        ["stickers", "--max-pixels", "100"],
        ["stickers", "--retag", "--max-pixels", "0"],
        ["stickers", "--retag", "--max-pixels", "-1"],
        ["stickers", "--retag", "--max-pixels", "12junk"],
        ["stickers", "--retag", "--max-pixels", "18446744073709551616"],
        ["stickers", "--retag", "--max-pixels"],
        ["stickers", "--retag", "--max-pixels", "100", "--learn-usage"],
        ["--max-pixels", "100"],
        ["replay", "dummy.jsonl", "--free"],
        ["replay", "--probe-db", "dummy.db", "--limit", "abc"],
        ["expressions", "--review", "--check"],
    ]:
        result = subprocess.run(
            [str(find_binary()), *arguments],
            capture_output=True,
            timeout=60,
            check=False,
        )
        assert result.returncode == 2, (arguments, result.stderr)


def test_replay_rejects_unknown_jsonl_keys(tmp_path):
    """Replay JSONL parser rejects unknown keys like `user_id` instead of silently ignoring them."""
    bad_log = tmp_path / "bad.jsonl"
    bad_log.write_text(
        json.dumps({"t": 0, "user_id": 1001, "name": "小明", "text": "你好"}) + "\n",
        encoding="utf-8",
    )
    config = tmp_path / "config.json"
    config.write_text(
        json.dumps(
            {
                "model": {"api_key": "$LILIA_TEST_KEY"},
                "chat": {"groups": [GROUP]},
                "data_dir": str(tmp_path / "data"),
            }
        ),
        encoding="utf-8",
    )
    result = subprocess.run(
        [str(find_binary()), "replay", str(bad_log), "--config", str(config)],
        env=dict(os.environ, LILIA_TEST_KEY=API_KEY),
        capture_output=True,
        timeout=60,
        check=False,
    )
    assert result.returncode != 0, result.stdout.decode(errors="replace")


def test_example_config_passes_check_config():
    """Shipped deploy/config.example.json stays valid under `lilia --check-config`."""
    example = ROOT / "deploy" / "config.example.json"
    result = subprocess.run(
        [str(find_binary()), "--check-config", "--config", str(example)],
        env=dict(
            os.environ,
            LILIA_ONEBOT_TOKEN="tok",
            DEEPSEEK_API_KEY="sk-example",
        ),
        capture_output=True,
        timeout=60,
        check=False,
    )
    assert result.returncode == 0, result.stderr.decode("utf-8", errors="replace")


def test_retag_pixel_budget(tmp_path):
    """The manual CLI forwards its override and retains the default without it."""
    requests = []

    class TaggingHandler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            requests.append(
                json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            )
            data = sse(
                [
                    message_start(5),
                    *text_block(0, "描述：猫摇头\n标签：摇头\n适合：是"),
                    *message_end("end_turn", 10),
                ]
            )
            self.send_response(200)
            self.send_header("content-type", "text/event-stream")
            self.send_header("content-length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    model = ThreadingHTTPServer(("127.0.0.1", 0), TaggingHandler)
    thread = threading.Thread(target=model.serve_forever, daemon=True)
    thread.start()
    try:
        data_dir = tmp_path / "data"
        data_dir.mkdir()
        gif = base64.b64decode("R0lGODlhAQABAIAAAAAAAP///ywAAAAAAQABAAACAUwAOw==")
        (data_dir / "tiny.gif").write_bytes(gif[:-1] + gif[19:])
        config = tmp_path / "config.json"
        config.write_text(
            json.dumps(
                {
                    "onebot": {"access_token": "$LILIA_TEST_ONEBOT_TOKEN"},
                    "model": {
                        "base_url": f"http://127.0.0.1:{model.server_port}",
                        "model": "fake-model",
                        "vision_model": "fake-model",
                        "api_key": "$LILIA_TEST_KEY",
                    },
                    "chat": {"groups": [GROUP]},
                    "data_dir": str(data_dir),
                }
            ),
            encoding="utf-8",
        )
        env = dict(os.environ, LILIA_TEST_ONEBOT_TOKEN=TOKEN, LILIA_TEST_KEY=API_KEY)
        database = tmp_path / "copy.db"
        command = [
            str(find_binary()),
            "stickers",
            "--db",
            str(database),
            "--config",
            str(config),
        ]
        subprocess.run(command, env=env, check=True, capture_output=True, timeout=60)
        with contextlib.closing(sqlite3.connect(database)) as db, db:
            db.execute(
                "INSERT INTO stickers (sha1, path, media_type, bytes, status, first_seen, last_seen) "
                "VALUES ('synthetic', 'tiny.gif', 'image/gif', ?, 'registered', 0, 0)",
                (len(gif) * 2 - 20,),
            )
        for budget, calls in [("1", 0), ("2", 1), (None, 2)]:
            options = [] if budget is None else ["--max-pixels", budget]
            result = subprocess.run(
                command + ["--retag", "--gifs", *options],
                env=env,
                capture_output=True,
                timeout=60,
                check=False,
            )
            assert result.returncode == (1 if budget == "1" else 0), result.stderr
            assert len(requests) == calls, result.stdout
            assert (
                b"tagged 0 of 1" if budget == "1" else b"tagged 1 of 1"
            ) in result.stdout
        for request in requests:
            assert (
                request["messages"][0]["content"][0]["source"]["media_type"]
                == "image/jpeg"
            )
    finally:
        model.shutdown()
        model.server_close()
        thread.join(timeout=5)
        thread.join(timeout=5)
