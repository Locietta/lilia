"""Real replay binary: Vertex 429 falls back to Gemini generateContent."""

import json
import os
import sqlite3
import subprocess
import threading

import pytest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from test_lilia import find_binary


@pytest.mark.parametrize(
    "model_name,effort,expected_thinking",
    [
        ("gemini-2.5-flash", None, {"thinkingBudget": 0}),
        ("gemini-2.5-flash", "minimal", {"thinkingBudget": 0}),
        ("gemini-2.5-flash", "medium", {"thinkingBudget": 8192}),
        ("gemini-3-flash", "minimal", {"thinkingLevel": "MINIMAL"}),
        ("gemini-3-pro", None, {"thinkingLevel": "LOW"}),
        ("gemini-3-pro", "low", {"thinkingLevel": "LOW"}),
        ("gemini-4-argon", None, {"thinkingLevel": "LOW"}),
        ("gemini-4-argon", "high", {"thinkingLevel": "HIGH"}),
    ],
)
def test_vertex_fallback_to_google_flex(
    tmp_path, model_name, effort, expected_thinking
):
    requests = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            requests.append((self.path, dict(self.headers), body))
            vertex = self.path.startswith("/v1/publishers/")
            if vertex:
                payload = {
                    "error": {
                        "code": 429,
                        "message": "quota",
                        "status": "RESOURCE_EXHAUSTED",
                    }
                }
            else:
                payload = {
                    "candidates": [
                        {
                            "finishReason": "STOP",
                            "content": {
                                "role": "model",
                                "parts": [
                                    {
                                        "functionCall": {
                                            "name": "stay_silent",
                                            "args": {"reason": "test"},
                                        }
                                    }
                                ],
                            },
                        }
                    ],
                    "usageMetadata": {
                        "promptTokenCount": 10,
                        "candidatesTokenCount": 5,
                        "totalTokenCount": 15,
                    },
                }
            data = json.dumps(payload).encode()
            self.send_response(429 if vertex else 200)
            self.send_header("content-type", "application/json")
            self.send_header("content-length", str(len(data)))
            if vertex:
                self.send_header("retry-after", "3600")
            self.end_headers()
            self.wfile.write(data)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    root = f"http://127.0.0.1:{server.server_port}"
    config = tmp_path / "config.json"
    config.write_text(
        json.dumps(
            {
                "model": {
                    "provider": "google-vertex",
                    "base_url": root,
                    "model": model_name,
                    "reasoning_effort": effort,
                    "service_tier": "flex",
                    "media_resolution": "medium",
                    "api_key": "$LILIA_VERTEX_TEST",
                    "bearer": True,
                    "fallbacks": [
                        {
                            "provider": "google",
                            "base_url": root,
                            "model": model_name,
                            "api_key": "$LILIA_GOOGLE_TEST",
                            "service_tier": "flex",
                        }
                    ],
                },
                "chat": {"groups": [555]},
                "learning": {"enabled": False},
                "data_dir": str(tmp_path / "data"),
            }
        ),
        encoding="utf-8",
    )
    log = tmp_path / "input.jsonl"
    log.write_text(
        json.dumps(
            {"t": 0, "uid": 3001, "name": "test", "text": "@莉莉娅 hello", "at": ["她"]}
        )
        + "\n",
        encoding="utf-8",
    )
    try:
        result = subprocess.run(
            [
                str(find_binary()),
                "replay",
                str(log),
                "--free",
                "--config",
                str(config),
            ],
            env=dict(
                os.environ,
                LILIA_VERTEX_TEST="vertex-test-token",
                LILIA_GOOGLE_TEST="google-test-key",
            ),
            capture_output=True,
            timeout=60,
        )
        assert result.returncode == 0, result.stderr.decode(errors="replace")
        assert len(requests) >= 2, result.stdout.decode(errors="replace")
        first, second = requests[:2]
        assert first[0] == f"/v1/publishers/google/models/{model_name}:generateContent"
        assert second[0] == f"/v1beta/models/{model_name}:generateContent"
        headers = [
            {key.lower(): value for key, value in item[1].items()}
            for item in (first, second)
        ]
        assert headers[0]["authorization"] == "Bearer vertex-test-token"
        assert headers[1]["x-goog-api-key"] == "google-test-key"
        assert "authorization" not in headers[1]
        assert "service_tier" not in first[2]["generationConfig"]
        assert "serviceTier" not in first[2]
        assert second[2]["serviceTier"] == "flex"
        for _, _, body in requests:
            generation = body["generationConfig"]
            assert "serviceTier" not in generation and "service_tier" not in generation
            assert generation.get("thinkingConfig") == expected_thinking
            assert generation.get("mediaResolution") == "MEDIA_RESOLUTION_MEDIUM"
            assert body["contents"]
            for content in body["contents"]:
                for part in content["parts"]:
                    assert part.get("text") != ""
        assert "systemInstruction" in second[2] and "contents" in second[2]
        assert second[2]["tools"][0]["functionDeclarations"]
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)


def test_decision_fallback_to_opencode_systemone(tmp_path):
    """Google Decisions 429 falls back to OpenCode Go SystemOne and gates silently."""
    requests = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            requests.append((self.path, dict(self.headers), body))
            if self.path == "/v1beta/decisions":
                payload = {
                    "error": {
                        "code": 429,
                        "status": "too_many_requests",
                        "message": "Your project has exceeded its monthly spending cap.",
                    }
                }
                status = 429
            elif self.path == "/systemone/v1/systemone":
                payload = {
                    "model": "gemini-decision-1",
                    "answers": {
                        "should_engage": {
                            "type": "noul",
                            "noul": 0.05,
                            "confidence": 0.95,
                        },
                        "addressee": {
                            "type": "choice",
                            "choice": "others",
                            "confidence": 0.96,
                            "probabilities": {
                                "to_lilia": 0.01,
                                "group": 0.02,
                                "others": 0.96,
                                "closing": 0.01,
                            },
                        },
                        "mid_burst": {"type": "noul", "noul": 0.1, "confidence": 0.9},
                    },
                    "usage": {"input_tokens": 120, "output_tokens": 0},
                }
                status = 200
            else:
                payload = {"error": {"message": f"unexpected path {self.path}"}}
                status = 500
            data = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("content-type", "application/json")
            self.send_header("content-length", str(len(data)))
            if status == 429:
                self.send_header("retry-after", "3600")
            self.end_headers()
            self.wfile.write(data)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    root = f"http://127.0.0.1:{server.server_port}"
    config = tmp_path / "config.json"
    config.write_text(
        json.dumps(
            {
                "model": {
                    "provider": "google",
                    "base_url": root,
                    "model": "gemini-4-neon",
                    "api_key": "$LILIA_GOOGLE_TEST",
                },
                "decision": {
                    "enabled": True,
                    "provider": "google",
                    "base_url": root,
                    "api_key": "$LILIA_GOOGLE_TEST",
                    "model": "gemini-decision-1",
                    "speaking_gate": True,
                    "fallbacks": [
                        {
                            "provider": "opencode",
                            "base_url": root,
                            "api_key": "$LILIA_OPENCODE_TEST",
                            "model": "gemini-decision-1",
                        }
                    ],
                },
                "chat": {"groups": [555]},
                "learning": {"enabled": False},
                "data_dir": str(tmp_path / "data"),
            }
        ),
        encoding="utf-8",
    )
    log = tmp_path / "input.jsonl"
    log.write_text(
        json.dumps({"t": 0, "uid": 3001, "name": "test", "text": "午饭吃啥"}) + "\n",
        encoding="utf-8",
    )
    try:
        result = subprocess.run(
            [str(find_binary()), "replay", str(log), "--free", "--config", str(config)],
            env=dict(
                os.environ,
                LILIA_GOOGLE_TEST="google-test-key",
                LILIA_OPENCODE_TEST="opencode-test-key",
            ),
            capture_output=True,
            timeout=60,
        )
        assert result.returncode == 0, result.stderr.decode(errors="replace")
        paths = [r[0] for r in requests]
        assert paths == ["/v1beta/decisions", "/systemone/v1/systemone"], paths
        google_hdrs = {k.lower(): v for k, v in requests[0][1].items()}
        sys1_hdrs = {k.lower(): v for k, v in requests[1][1].items()}
        assert google_hdrs["x-goog-api-key"] == "google-test-key"
        assert sys1_hdrs["authorization"] == "Bearer opencode-test-key"
        assert "x-goog-api-key" not in sys1_hdrs
        assert sys1_hdrs.get("x-opencode-session") == "lilia-decision"
        assert "input" in requests[0][2] and "state" not in requests[0][2]
        assert "state" in requests[1][2] and "input" not in requests[1][2]
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)


def _start_server(handler_cls):
    server = ThreadingHTTPServer(("127.0.0.1", 0), handler_cls)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    return server, thread, f"http://127.0.0.1:{server.server_port}"


def _silent_gate_payload():
    return {
        "model": "gemini-decision-1",
        "answers": {
            "should_engage": {"type": "noul", "noul": 0.05, "confidence": 0.95},
            "addressee": {
                "type": "choice",
                "choice": "others",
                "confidence": 0.96,
                "probabilities": {
                    "to_lilia": 0.01,
                    "group": 0.02,
                    "others": 0.96,
                    "closing": 0.01,
                },
            },
            "mid_burst": {"type": "noul", "noul": 0.1, "confidence": 0.9},
        },
        "usage": {"input_tokens": 120, "output_tokens": 0},
    }


def test_decision_cross_provider_url_and_credential_isolation(tmp_path):
    """Cross-provider make_decision isolates URLs & credentials and skips inner retries in chains."""
    google_requests = []
    opencode_requests = []

    class GoogleHandler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            hdrs = {k.lower(): v for k, v in self.headers.items()}
            google_requests.append((self.path, hdrs, body))
            if hdrs.get("x-goog-api-key") == "google-pass-key":
                status = 200
                payload = _silent_gate_payload()
            else:
                status = 429
                payload = {
                    "error": {
                        "code": 429,
                        "status": "too_many_requests",
                        "message": "rate limit",
                    }
                }
            data = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("content-type", "application/json")
            self.send_header("content-length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    class OpenCodeHandler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            hdrs = {k.lower(): v for k, v in self.headers.items()}
            opencode_requests.append((self.path, hdrs, body))
            if hdrs.get("authorization") == "Bearer opencode-fail-key":
                status = 429
                payload = {
                    "error": {
                        "code": 429,
                        "status": "too_many_requests",
                        "message": "opencode quota",
                    }
                }
            else:
                status = 200
                payload = _silent_gate_payload()
            data = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("content-type", "application/json")
            self.send_header("content-length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    g_srv, g_thr, g_root = _start_server(GoogleHandler)
    o_srv, o_thr, o_root = _start_server(OpenCodeHandler)
    log = tmp_path / "input.jsonl"
    log.write_text(
        json.dumps({"t": 0, "uid": 3001, "name": "test", "text": "午饭吃啥"}) + "\n",
        encoding="utf-8",
    )
    try:
        # Case 1: Google#1 (429) -> Google#2 (inherits google URL, own key, 429) -> OpenCode (own URL + Bearer).
        # Because links.size() > 1 sets max_retries=0, each Google link is attempted exactly once (no 429 retry).
        cfg1 = tmp_path / "cfg1.json"
        cfg1.write_text(
            json.dumps(
                {
                    "model": {
                        "provider": "google",
                        "base_url": g_root,
                        "model": "gemini-4-neon",
                        "api_key": "$LILIA_MODEL_KEY",
                    },
                    "decision": {
                        "enabled": True,
                        "provider": "google",
                        "base_url": g_root,
                        "api_key": "$LILIA_GOOGLE_1",
                        "model": "gemini-decision-1",
                        "speaking_gate": True,
                        "fallbacks": [
                            {
                                "provider": "google",
                                "api_key": "$LILIA_GOOGLE_2",
                                "model": "gemini-decision-1",
                            },
                            {
                                "provider": "opencode",
                                "base_url": o_root,
                                "api_key": "$LILIA_OPENCODE_OK",
                                "model": "gemini-decision-1",
                            },
                        ],
                    },
                    "chat": {"groups": [555]},
                    "learning": {"enabled": False},
                    "data_dir": str(tmp_path / "data1"),
                }
            ),
            encoding="utf-8",
        )
        res1 = subprocess.run(
            [str(find_binary()), "replay", str(log), "--free", "--config", str(cfg1)],
            env=dict(
                os.environ,
                LILIA_MODEL_KEY="model-key",
                LILIA_GOOGLE_1="google-key-1",
                LILIA_GOOGLE_2="google-key-2",
                LILIA_OPENCODE_OK="opencode-ok-key",
            ),
            capture_output=True,
            timeout=60,
        )
        assert res1.returncode == 0, res1.stderr.decode(errors="replace")
        assert [(p, h.get("x-goog-api-key")) for p, h, _ in google_requests] == [
            ("/v1beta/decisions", "google-key-1"),
            ("/v1beta/decisions", "google-key-2"),
        ], google_requests
        for _, h, _ in google_requests:
            assert "authorization" not in h
        assert len(opencode_requests) == 1, opencode_requests
        assert opencode_requests[0][0] == "/systemone/v1/systemone"
        assert opencode_requests[0][1].get("authorization") == "Bearer opencode-ok-key"
        assert "x-goog-api-key" not in opencode_requests[0][1]

        # Case 2: OpenCode primary inherits model.api_key when model.provider == "opencode",
        # and Google fallback uses its own URL + x-goog-api-key without inheriting OpenCode Bearer auth.
        google_requests.clear()
        opencode_requests.clear()
        cfg2 = tmp_path / "cfg2.json"
        cfg2.write_text(
            json.dumps(
                {
                    "model": {
                        "provider": "opencode",
                        "base_url": o_root,
                        "model": "deepseek-v4.1-flash",
                        "api_key": "$LILIA_OPENCODE_FAIL",
                    },
                    "decision": {
                        "enabled": True,
                        "provider": "opencode",
                        "base_url": o_root,
                        "model": "gemini-decision-1",
                        "speaking_gate": True,
                        "fallbacks": [
                            {
                                "provider": "google",
                                "base_url": g_root,
                                "api_key": "$LILIA_GOOGLE_PASS",
                                "model": "gemini-decision-1",
                            }
                        ],
                    },
                    "chat": {"groups": [555]},
                    "learning": {"enabled": False},
                    "data_dir": str(tmp_path / "data2"),
                }
            ),
            encoding="utf-8",
        )
        res2 = subprocess.run(
            [str(find_binary()), "replay", str(log), "--free", "--config", str(cfg2)],
            env=dict(
                os.environ,
                LILIA_OPENCODE_FAIL="opencode-fail-key",
                LILIA_GOOGLE_PASS="google-pass-key",
            ),
            capture_output=True,
            timeout=60,
        )
        assert res2.returncode == 0, res2.stderr.decode(errors="replace")
        assert len(opencode_requests) == 1
        assert opencode_requests[0][0] == "/systemone/v1/systemone"
        assert (
            opencode_requests[0][1].get("authorization") == "Bearer opencode-fail-key"
        )
        assert "x-goog-api-key" not in opencode_requests[0][1]
        assert len(google_requests) == 1
        assert google_requests[0][0] == "/v1beta/decisions"
        assert google_requests[0][1].get("x-goog-api-key") == "google-pass-key"
        assert "authorization" not in google_requests[0][1]
    finally:
        for srv, thr in ((g_srv, g_thr), (o_srv, o_thr)):
            srv.shutdown()
            srv.server_close()
            thr.join(timeout=5)


def test_jargon_classify_scope_cli_hardening(tmp_path):
    """`lilia jargon --classify-scope` returns non-zero on failure and never overwrites concurrent scope updates."""
    data_dir = tmp_path / "data"
    db_path = data_dir / "lilia.db"
    mode = {"fail": True}

    class ScopeHandler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            _ = self.rfile.read(int(self.headers["Content-Length"]))
            if mode["fail"]:
                payload = {
                    "error": {
                        "code": 500,
                        "status": "INTERNAL",
                        "message": "decision backend down",
                    }
                }
                status = 500
            else:
                # Simulate live learning concurrently classifying term_1 ("词条甲") before CLI writes back.
                with sqlite3.connect(db_path) as conn:
                    conn.execute(
                        "UPDATE jargon SET scope = 'global' WHERE content = '词条甲'"
                    )
                    conn.commit()
                payload = {
                    "model": "gemini-decision-1",
                    "answers": {
                        "term_1": {
                            "type": "choice",
                            "choice": "group",
                            "confidence": 0.9,
                        },
                        "term_2": {
                            "type": "choice",
                            "choice": "group",
                            "confidence": 0.95,
                        },
                    },
                    "usage": {"input_tokens": 80, "output_tokens": 0},
                }
                status = 200
            data = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("content-type", "application/json")
            self.send_header("content-length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    srv, thr, root = _start_server(ScopeHandler)
    config = tmp_path / "config.json"
    config.write_text(
        json.dumps(
            {
                "model": {
                    "provider": "google",
                    "base_url": root,
                    "model": "gemini-4-neon",
                    "api_key": "$LILIA_GOOGLE_TEST",
                },
                "decision": {
                    "enabled": True,
                    "provider": "google",
                    "base_url": root,
                    "api_key": "$LILIA_GOOGLE_TEST",
                    "model": "gemini-decision-1",
                },
                "chat": {"groups": [555]},
                "data_dir": str(data_dir),
            }
        ),
        encoding="utf-8",
    )
    env = dict(os.environ, LILIA_GOOGLE_TEST="google-test-key")
    try:
        # Initialize schema via CLI, then seed two unclassified AI jargon terms.
        init_res = subprocess.run(
            [
                str(find_binary()),
                "jargon",
                "--set",
                "初始化",
                "占位",
                "--config",
                str(config),
            ],
            env=env,
            capture_output=True,
            timeout=60,
        )
        assert init_res.returncode == 0, init_res.stderr.decode(errors="replace")
        with sqlite3.connect(db_path) as conn:
            conn.execute(
                "INSERT INTO jargon (content, meaning, is_jargon, count, created_by, first_seen, last_seen, scope) "
                "VALUES ('词条甲', '含义甲', 1, 20, 'AI', 100, 200, ''), "
                "       ('词条乙', '含义乙', 1, 10, 'AI', 100, 200, '')"
            )
            conn.commit()

        # 1. Batch failure must exit non-zero (1) and leave rows unclassified.
        fail_res = subprocess.run(
            [str(find_binary()), "jargon", "--classify-scope", "--config", str(config)],
            env=env,
            capture_output=True,
            timeout=60,
        )
        assert fail_res.returncode == 1, fail_res.stdout.decode(errors="replace")
        assert "失败: 2" in fail_res.stdout.decode("utf-8", errors="replace")

        # 2. Succeeding batch must skip concurrently updated row (preserving 'global') and update the unset row.
        mode["fail"] = False
        ok_res = subprocess.run(
            [str(find_binary()), "jargon", "--classify-scope", "--config", str(config)],
            env=env,
            capture_output=True,
            timeout=60,
        )
        out = ok_res.stdout.decode("utf-8", errors="replace")
        assert ok_res.returncode == 0, ok_res.stderr.decode(errors="replace") + out
        assert "1/2" in out and "并发已更新跳过: 1" in out and "失败: 0" in out, out
        with sqlite3.connect(db_path) as conn:
            rows = dict(
                conn.execute(
                    "SELECT content, scope FROM jargon WHERE content IN ('词条甲', '词条乙')"
                ).fetchall()
            )
        assert rows == {"词条甲": "global", "词条乙": "group"}, rows
    finally:
        srv.shutdown()
        srv.server_close()
        thr.join(timeout=5)


def test_decision_prohibited_content_no_cascade(tmp_path):
    """400 prohibited_content short-circuits DecisionChain without cascading to Google#2 or OpenCode."""
    decision_hits = []
    chat_hits = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            _ = self.rfile.read(int(self.headers["Content-Length"]))
            hdrs = {k.lower(): v for k, v in self.headers.items()}
            if self.path in ("/v1beta/decisions", "/systemone/v1/systemone"):
                decision_hits.append(
                    (
                        self.path,
                        hdrs.get("x-goog-api-key", hdrs.get("authorization", "")),
                    )
                )
                self.send_response(400)
                self.send_header("Content-Type", "application/json")
                self.end_headers()
                self.wfile.write(
                    json.dumps(
                        {
                            "error": {
                                "code": 400,
                                "status": "prohibited_content",
                                "message": "Input blocked by safety policy",
                            }
                        }
                    ).encode()
                )
                return
            chat_hits.append(self.path)
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(
                json.dumps(
                    {
                        "responseId": "resp-prohibited-fallthrough",
                        "modelVersion": "gemini-4-neon",
                        "usageMetadata": {
                            "promptTokenCount": 50,
                            "candidatesTokenCount": 10,
                            "totalTokenCount": 60,
                        },
                        "candidates": [
                            {
                                "finishReason": "STOP",
                                "content": {
                                    "role": "model",
                                    "parts": [
                                        {
                                            "functionCall": {
                                                "name": "stay_silent",
                                                "args": {"reason": "nothing to say"},
                                            }
                                        }
                                    ],
                                },
                            }
                        ],
                    }
                ).encode()
            )

    srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thr = threading.Thread(target=srv.serve_forever, daemon=True)
    thr.start()
    try:
        root = f"http://127.0.0.1:{srv.server_address[1]}"
        log = tmp_path / "prohibited.jsonl"
        log.write_text(
            json.dumps(
                {
                    "time": 1760000000,
                    "user_id": 1001,
                    "name": "小明",
                    "text": "随便发一句话测试门控拦截",
                }
            )
            + "\n",
            encoding="utf-8",
        )
        cfg = tmp_path / "config.json"
        cfg.write_text(
            json.dumps(
                {
                    "model": {
                        "provider": "google",
                        "base_url": root,
                        "model": "gemini-4-neon",
                        "api_key": "$LILIA_G1",
                    },
                    "decision": {
                        "enabled": True,
                        "provider": "google",
                        "base_url": root,
                        "api_key": "$LILIA_G1",
                        "model": "gemini-decision-1",
                        "speaking_gate": True,
                        "fallbacks": [
                            {
                                "provider": "google",
                                "base_url": root,
                                "api_key": "$LILIA_G2",
                                "model": "gemini-decision-1",
                            },
                            {
                                "provider": "opencode",
                                "base_url": root,
                                "api_key": "$LILIA_OC",
                                "model": "gemini-decision-1",
                            },
                        ],
                    },
                    "chat": {"groups": [555]},
                    "learning": {"enabled": False},
                    "data_dir": str(tmp_path / "data"),
                }
            ),
            encoding="utf-8",
        )
        res = subprocess.run(
            [str(find_binary()), "replay", str(log), "--free", "--config", str(cfg)],
            env=dict(
                os.environ, LILIA_G1="g1-key", LILIA_G2="g2-key", LILIA_OC="oc-key"
            ),
            capture_output=True,
            timeout=60,
        )
        assert res.returncode == 0, res.stderr.decode(errors="replace")
        # Only primary Google#1 hit once; neither Google#2 nor OpenCode was called.
        assert decision_hits == [("/v1beta/decisions", "g1-key")], decision_hits
        assert len(chat_hits) == 1, chat_hits
    finally:
        srv.shutdown()
        srv.server_close()
        thr.join(timeout=5)
