#!/usr/bin/env python3
"""Check upstream #414 and #420 against a dedicated loopback Qwen4 test server."""
from __future__ import annotations

import argparse
import concurrent.futures
from contextlib import ExitStack
import json
from pathlib import Path
import threading
from typing import Mapping
import urllib.error
import urllib.parse
import urllib.request

if __package__:
    from . import qwen4
    from .serve_contract import ContractError, auth_headers, json_response
else:
    import qwen4
    from serve_contract import ContractError, auth_headers, json_response


def post(url: str, payload: dict, headers: Mapping[str, str]):
    request = urllib.request.Request(
        url + "/v1/chat/completions", json.dumps(payload).encode(),
        {**headers, "Content-Type": "application/json"}, method="POST")
    try:
        return urllib.request.urlopen(request, timeout=90)
    except urllib.error.HTTPError as error:
        return error


def payload(model: str, *, stream: bool, length: int, salt: int) -> dict:
    return {"model": model, "stream": stream, "reasoning_effort": qwen4.openai_effort("off"),
            "max_tokens": 32768 if length > 256 else 1024,
            "temperature": 0, "messages": [{"role": "user", "content":
            f"Return a JSON string of lowercase letters. Request {salt}."}],
            "response_format": {"type": "json_schema", "json_schema": {
                "name": "long_string", "strict": True,
                "schema": {"type": "string", "minLength": length, "maxLength": length}}}}


def require(condition: bool, reason: str) -> None:
    if not condition:
        raise ContractError(reason)


def require_health(url: str) -> None:
    require(json_response(url, "GET", "/health", timeout=10) == {"status": "ok"},
            "test server did not remain healthy")


def prefix(url: str, model: str, concurrency: int, headers: Mapping[str, str]) -> dict:
    counts = []
    reused = []
    for round_number in range(4):
        request = payload(model, stream=False, length=256, salt=round_number)
        request["prompt_cache_options"] = {"mode": "explicit"}
        request["messages"][0]["content"] = [{
            "type": "text",
            "text": f"Shared prefix {round_number}. " + "alpha " * (65 + 67 * round_number),
            "prompt_cache_breakpoint": {"mode": "explicit"},
        }, {"type": "text", "text": "Return a JSON string of lowercase letters."}]
        # Retain a real source rather than only submitting equal uncached prompts.
        json_response(url, "POST", "/v1/chat/completions", request, headers=headers, timeout=90)
        barrier = threading.Barrier(concurrency)

        def run(_):
            barrier.wait(timeout=10)
            body = json_response(url, "POST", "/v1/chat/completions", request, headers=headers, timeout=90)
            choice = body["choices"][0]
            require(choice["finish_reason"] == "stop", "shared-prefix request did not complete")
            content = json.loads(choice["message"]["content"])
            require(isinstance(content, str) and len(content) == 256, "shared-prefix output violated schema")
            usage = body["usage"]
            cached = usage["prompt_tokens_details"]["cached_tokens"]
            require(cached > 0, "identical requests did not share their retained prefix")
            return usage["completion_tokens"], cached

        with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as pool:
            for generated, cached in pool.map(run, range(concurrency)):
                counts.append(generated)
                reused.append(cached)
        require_health(url)
    require(any(cached % 64 for cached in reused), "fixture never reused a partial tail page")
    return {"issue": 414, "requests": len(counts), "completion_tokens": counts,
            "reused_tokens": reused, "health": 200, "verdict": "not_reproduced"}


def timeout(url: str, model: str, concurrency: int, headers: Mapping[str, str]) -> dict:
    with ExitStack() as blockers:
        # Wait for a content event, not just headers, to observe admission of each resident.
        for row in range(concurrency):
            response = blockers.enter_context(post(url, payload(model, stream=True, length=8192, salt=100 + row),
                                                   headers))
            require(response.status == 200 and response.headers.get_content_type() == "text/event-stream",
                    "resident did not start a stream")
            for line in response:
                if not line.startswith(b"data: "):
                    continue
                if line.strip() == b"data: [DONE]":
                    raise ContractError("resident ended before producing content")
                event = json.loads(line[6:])
                require("error" not in event, "resident stream failed")
                if any(choice.get("delta", {}).get("content") for choice in event.get("choices", [])):
                    break
            else:
                raise ContractError("resident ended before producing content")
        result = json_response(
            url, "POST", "/v1/chat/completions",
            {"model": model, "stream": True, "max_tokens": 1,
             "reasoning_effort": qwen4.openai_effort("off"),
             "messages": [{"role": "user", "content": "hi"}]},
            headers=headers, expected_status=503, timeout=90,
        )
        error = result.get("error")
        require(isinstance(error, dict) and error.get("code") == "request_queue_timeout",
                "HTTP 503 did not report request_queue_timeout")
    require_health(url)
    return {"issue": 420, "status": 503, "code": "request_queue_timeout",
            "content_type": "application/json", "residents": concurrency, "verdict": "fixed"}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("issue", choices=("414", "420"))
    parser.add_argument("--url", required=True)
    parser.add_argument("--model", default=qwen4.MODEL_ID)
    parser.add_argument("--api-key-file", type=Path)
    parser.add_argument("--concurrency", type=int, choices=(1, 2), default=2,
                        help="must match the dedicated server's max-concurrency")
    args = parser.parse_args()
    url = urllib.parse.urlsplit(args.url)
    if url.scheme != "http" or url.hostname not in ("127.0.0.1", "::1"):
        parser.error("--url must address the dedicated test server on HTTP loopback")
    probe = prefix if args.issue == "414" else timeout
    print(json.dumps(probe(args.url.rstrip("/"), args.model, args.concurrency, auth_headers(args.api_key_file))))


if __name__ == "__main__":
    main()
