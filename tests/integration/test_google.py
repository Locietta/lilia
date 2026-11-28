"""Real replay binary: Vertex 429 falls back to Gemini generateContent."""

import json
import os
import subprocess
import threading

import pytest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from test_lilia import find_binary


@pytest.mark.parametrize(
    "model_name,effort,expected_thinking",
    [
        ("gemini-2.5-flash", None, {"thinkingBudget": 0}),
        ("gemini-2.5-flash", "medium", {"thinkingBudget": 8192}),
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
