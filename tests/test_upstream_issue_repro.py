"""Replay the queue timeout's HTTP and SSE responses without a real server."""
from __future__ import annotations

from email.message import Message
import io
import json
import unittest
from unittest.mock import patch
import urllib.error

from tools.smoke import qwen4, upstream_issue_repro as issue
from tools.smoke.serve_contract import ContractError


def response(body: bytes, status: int, kind: str) -> io.BytesIO:
    stream = io.BytesIO(body)
    stream.status = status
    stream.headers = Message()
    stream.headers["Content-Type"] = kind
    return stream


class QueueTimeoutTests(unittest.TestCase):
    def probe(self, status: int, kind: str, body: bytes) -> dict:
        url = "http://127.0.0.1:18080"
        delta = b'data: {"choices":[{"delta":{"content":"some content"}}]}\n\n'
        residents = [response(delta, 200, "text/event-stream") for _ in range(2)]
        result = response(body, status, kind)
        terminal = (urllib.error.HTTPError(url, status, "Service Unavailable", result.headers, result)
                    if status >= 400 else result)
        health = response(b'{"status":"ok"}', 200, "application/json")
        with patch.object(issue.urllib.request, "urlopen", side_effect=[*residents, terminal, health]):
            try:
                return issue.timeout(url, qwen4.MODEL_ID, 2, {"Authorization": "Bearer fixture"})
            finally:
                self.assertTrue(all(resident.closed for resident in residents))

    def test_json_queue_timeout_is_distinguished_from_a_started_stream(self):
        error = {"error": {"code": "request_queue_timeout"}}
        body = json.dumps(error).encode()
        self.assertEqual(self.probe(503, "application/json", body)["verdict"], "fixed")
        with self.assertRaisesRegex(ContractError, "expected 503 application/json"):
            self.probe(200, "text/event-stream", b"data: " + body + b"\n\n")

    def test_unrelated_503_does_not_pass(self):
        with self.assertRaisesRegex(ContractError, "did not report request_queue_timeout"):
            self.probe(503, "application/json", b'{"error":{"code":"server_stopping"}}')


if __name__ == "__main__":
    unittest.main()
