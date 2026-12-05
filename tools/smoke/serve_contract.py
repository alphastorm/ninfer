"""Exercise the implemented NInfer HTTP product contract with the standard library."""

from __future__ import annotations

import argparse
import json
import time
import urllib.error
import urllib.request
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Mapping

if __package__:
    from . import qwen4
else:
    import qwen4

# A one-pixel PNG. The target frontend performs its normal resize/patch expansion.
_IMAGE_DATA_URI = (
    "data:image/png;base64,"
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUB"
    "AScY42YAAAAASUVORK5CYII="
)


class ContractError(RuntimeError):
    pass


@dataclass(frozen=True)
class Response:
    status: int
    content_type: str
    body: bytes


def request(
    base_url: str,
    method: str,
    path: str,
    payload: Any | None = None,
    *,
    headers: Mapping[str, str] | None = None,
    timeout: float = 300,
) -> Response:
    body = None
    request_headers = {"Accept": "application/json"}
    if payload is not None:
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        request_headers["Content-Type"] = "application/json"
    if headers:
        request_headers.update(headers)
    req = urllib.request.Request(
        base_url + path, data=body, headers=request_headers, method=method
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as response:
            return Response(
                status=response.status,
                content_type=response.headers.get_content_type(),
                body=response.read(),
            )
    except urllib.error.HTTPError as error:
        with error:
            return Response(error.code, error.headers.get_content_type(), error.read())


def json_response(
    base_url: str,
    method: str,
    path: str,
    payload: Any | None = None,
    *,
    headers: Mapping[str, str] | None = None,
    expected_status: int = 200,
    timeout: float = 300,
) -> dict[str, Any]:
    response = request(base_url, method, path, payload, headers=headers, timeout=timeout)
    if response.status != expected_status or response.content_type != "application/json":
        raise ContractError(
            f"{method} {path} returned status={response.status} content-type={response.content_type}; "
            f"expected {expected_status} application/json"
        )
    try:
        value = json.loads(response.body)
    except json.JSONDecodeError as error:
        raise ContractError(f"{method} {path} returned invalid JSON") from error
    if not isinstance(value, dict):
        raise ContractError(f"{method} {path} did not return a JSON object")
    return value


def auth_headers(path: Path | None) -> dict[str, str]:
    if path is None:
        return {}
    try:
        key = path.read_bytes().removesuffix(b"\n").removesuffix(b"\r")
    except OSError as error:
        raise ContractError("failed to read --api-key-file") from error
    if not key or any(byte < 0x21 or byte > 0x7E for byte in key):
        raise ContractError("--api-key-file must contain one non-empty ASCII token")
    return {"Authorization": f"Bearer {key.decode('ascii')}"}


def wait_for_health(base_url: str, timeout: float) -> None:
    deadline = time.monotonic() + timeout
    last_error: Exception | None = None
    while (remaining := deadline - time.monotonic()) > 0:
        try:
            if json_response(base_url, "GET", "/health", timeout=min(1, remaining)) == {"status": "ok"}:
                return
        except (ContractError, OSError) as error:
            last_error = error
        time.sleep(0.25)
    raise ContractError(
        f"server did not become healthy within {timeout:g}s: {last_error}"
    )


def require_usage(usage: Any, prompt_key: str, completion_key: str) -> tuple[int, int]:
    if not isinstance(usage, dict):
        raise ContractError("response usage is not an object")
    prompt = usage.get(prompt_key)
    completion = usage.get(completion_key)
    if type(prompt) is not int or prompt <= 0:
        raise ContractError(f"invalid {prompt_key}: {prompt!r}")
    if type(completion) is not int or completion < 0:
        raise ContractError(f"invalid {completion_key}: {completion!r}")
    return prompt, completion


def require_greedy_usage_parity(streamed: dict[str, Any], reference: dict[str, Any]) -> None:
    """Compare accounting without requiring equal cache hits across two requests."""
    normalized = []
    for usage in (streamed, reference):
        prompt, completion = require_usage(usage, "prompt_tokens", "completion_tokens")
        if usage.get("total_tokens") != prompt + completion:
            raise ContractError("greedy comparison usage has an invalid total_tokens")
        details = usage.get("prompt_tokens_details")
        if not isinstance(details, dict):
            raise ContractError("greedy comparison usage omitted prompt_tokens_details")
        cached = details.get("cached_tokens")
        if type(cached) is not int or not 0 <= cached <= prompt:
            raise ContractError("greedy comparison usage has invalid cached_tokens")
        normalized.append({
            **usage,
            "prompt_tokens_details": {
                key: value for key, value in details.items() if key != "cached_tokens"
            },
        })
    if normalized[0] != normalized[1]:
        raise ContractError("streamed token accounting differs from non-streaming output")


def openai_nonstream(
    base_url: str,
    model: str,
    messages: list[dict[str, Any]],
    *,
    max_tokens: int,
    stop: list[str] | None = None,
    headers: Mapping[str, str] | None = None,
) -> dict[str, Any]:
    payload: dict[str, Any] = {
        "model": model,
        "messages": messages,
        "max_completion_tokens": max_tokens,
        "temperature": 0,
    }
    if model == qwen4.MODEL_ID:
        payload["reasoning_effort"] = qwen4.openai_effort("off")
    if stop is not None:
        payload["stop"] = stop
    response = json_response(base_url, "POST", "/v1/chat/completions", payload, headers=headers)
    choices = response.get("choices")
    if not isinstance(choices, list) or len(choices) != 1:
        raise ContractError("OpenAI response must contain exactly one choice")
    choice = choices[0]
    message = choice.get("message") if isinstance(choice, dict) else None
    if not isinstance(message, dict) or not isinstance(message.get("content"), str):
        raise ContractError("OpenAI response is missing assistant content")
    if choice.get("finish_reason") not in {"stop", "length", "tool_calls"}:
        raise ContractError(
            f"invalid OpenAI finish_reason: {choice.get('finish_reason')!r}"
        )
    prompt, completion = require_usage(
        response.get("usage"), "prompt_tokens", "completion_tokens"
    )
    if completion > max_tokens:
        raise ContractError("OpenAI output exceeds the requested token budget")
    usage = response["usage"]
    if usage.get("total_tokens") != prompt + completion:
        raise ContractError("OpenAI total_tokens does not equal prompt + completion")
    return response


def parse_openai_stream(response: Response) -> tuple[str, str, str, dict[str, Any]]:
    if response.status != 200 or response.content_type != "text/event-stream":
        raise ContractError(
            f"OpenAI stream returned status={response.status} content-type={response.content_type}"
        )
    content: list[str] = []
    reasoning: list[str] = []
    finish_reason: str | None = None
    usage: dict[str, Any] | None = None
    saw_role = False
    saw_done = False
    for block in response.body.decode("utf-8").replace("\r\n", "\n").split("\n\n"):
        if not block:
            continue
        lines = [line[6:] for line in block.splitlines() if line.startswith("data: ")]
        if len(lines) != 1:
            raise ContractError(f"malformed OpenAI SSE block: {block!r}")
        if lines[0] == "[DONE]":
            if saw_done:
                raise ContractError("OpenAI stream emitted [DONE] more than once")
            saw_done = True
            continue
        if saw_done:
            raise ContractError("OpenAI stream emitted data after [DONE]")
        try:
            event = json.loads(lines[0])
        except json.JSONDecodeError as error:
            raise ContractError("OpenAI stream contained invalid JSON") from error
        choices = event.get("choices")
        if not isinstance(choices, list):
            raise ContractError("OpenAI stream event is missing choices")
        event_usage = event.get("usage")
        if event_usage is not None:
            if choices:
                raise ContractError("OpenAI usage event unexpectedly contains choices")
            if usage is not None:
                raise ContractError("OpenAI stream emitted usage more than once")
            if finish_reason is None:
                raise ContractError(
                    "OpenAI stream emitted usage before its finish event"
                )
            usage = event_usage
            continue
        if usage is not None:
            raise ContractError("OpenAI stream emitted an event after usage")
        if len(choices) != 1:
            raise ContractError("ordinary OpenAI stream event must contain one choice")
        if finish_reason is not None:
            raise ContractError("OpenAI stream emitted an event after its finish event")
        choice = choices[0]
        delta = choice.get("delta")
        if not isinstance(delta, dict):
            raise ContractError("OpenAI stream choice is missing delta")
        if "role" in delta:
            if saw_role or delta.get("role") != "assistant":
                raise ContractError("invalid or duplicate assistant-role event")
            saw_role = True
        if "content" in delta:
            if not isinstance(delta["content"], str):
                raise ContractError("OpenAI content delta is not a string")
            content.append(delta["content"])
        if "reasoning_content" in delta:
            if not isinstance(delta["reasoning_content"], str):
                raise ContractError("OpenAI reasoning delta is not a string")
            reasoning.append(delta["reasoning_content"])
        reason = choice.get("finish_reason")
        if reason is not None:
            if finish_reason is not None or reason not in {
                "stop",
                "length",
                "tool_calls",
            }:
                raise ContractError(
                    f"invalid or duplicate OpenAI finish reason: {reason!r}"
                )
            finish_reason = reason
    if not saw_role or not saw_done or finish_reason is None or usage is None:
        raise ContractError(
            "OpenAI stream did not complete its role/finish/usage/[DONE] contract"
        )
    prompt, completion = require_usage(usage, "prompt_tokens", "completion_tokens")
    if usage.get("total_tokens") != prompt + completion:
        raise ContractError(
            "OpenAI streamed total_tokens does not equal prompt + completion"
        )
    return "".join(content), "".join(reasoning), finish_reason, usage


def response_text(response: dict[str, Any]) -> tuple[str, str]:
    output = response.get("output")
    if not isinstance(output, list):
        raise ContractError("Responses output is not an array")
    content: list[str] = []
    reasoning: list[str] = []
    for item in output:
        if not isinstance(item, dict):
            raise ContractError("Responses output contains a non-object Item")
        item_type = item.get("type")
        parts = item.get("content", [])
        if item_type in {"message", "reasoning"} and not isinstance(parts, list):
            raise ContractError(f"Responses {item_type} content is not an array")
        for part in parts:
            if not isinstance(part, dict) or not isinstance(part.get("text"), str):
                raise ContractError("Responses text content part has the wrong shape")
            if part.get("type") == "output_text":
                content.append(part["text"])
            elif part.get("type") == "reasoning_text":
                reasoning.append(part["text"])
            else:
                raise ContractError(
                    f"unexpected Responses content type: {part.get('type')!r}"
                )
    return "".join(content), "".join(reasoning)


def require_responses_usage(usage: Any) -> tuple[int, int]:
    prompt, completion = require_usage(usage, "input_tokens", "output_tokens")
    if usage.get("total_tokens") != prompt + completion:
        raise ContractError("Responses total_tokens does not equal input + output")
    input_details = usage.get("input_tokens_details")
    output_details = usage.get("output_tokens_details")
    if not isinstance(input_details, dict) or not isinstance(
        input_details.get("cached_tokens"), int
    ):
        raise ContractError("Responses cached-token usage is missing")
    if not isinstance(output_details, dict) or not isinstance(
        output_details.get("reasoning_tokens"), int
    ):
        raise ContractError("Responses reasoning-token usage is missing")
    return prompt, completion


def responses_nonstream(
    base_url: str,
    model: str,
    input_value: Any,
    *,
    store: bool,
    previous_response_id: str | None = None,
    headers: Mapping[str, str] | None = None,
) -> dict[str, Any]:
    payload: dict[str, Any] = {
        "model": model,
        "input": input_value,
        "max_output_tokens": 16,
        "temperature": 0,
        "store": store,
    }
    if model == qwen4.MODEL_ID:
        payload["reasoning"] = {"effort": qwen4.openai_effort("off")}
    if previous_response_id is not None:
        payload["previous_response_id"] = previous_response_id
    response = json_response(base_url, "POST", "/v1/responses", payload, headers=headers)
    if response.get("object") != "response" or response.get("status") not in {
        "completed",
        "incomplete",
    }:
        raise ContractError("Responses non-streaming envelope has the wrong shape")
    if not isinstance(response.get("id"), str) or not response["id"].startswith(
        "resp_"
    ):
        raise ContractError("Responses non-streaming envelope has an invalid id")
    if response.get("model") != model or response.get("store") is not store:
        raise ContractError("Responses non-streaming request fields were not echoed")
    _, completion = require_responses_usage(response.get("usage"))
    if completion > payload["max_output_tokens"]:
        raise ContractError("Responses output exceeds the requested token budget")
    response_text(response)
    return response


def parse_responses_stream(response: Response) -> tuple[str, str, dict[str, Any]]:
    if response.status != 200 or response.content_type != "text/event-stream":
        raise ContractError(
            "Responses stream returned "
            f"status={response.status} content-type={response.content_type}"
        )
    content: list[str] = []
    reasoning: list[str] = []
    terminal: dict[str, Any] | None = None
    expected_sequence = 0
    for block in response.body.decode("utf-8").replace("\r\n", "\n").split("\n\n"):
        if not block:
            continue
        event_lines = [
            line[7:] for line in block.splitlines() if line.startswith("event: ")
        ]
        data_lines = [
            line[6:] for line in block.splitlines() if line.startswith("data: ")
        ]
        if len(event_lines) != 1 or len(data_lines) != 1 or data_lines[0] == "[DONE]":
            raise ContractError(f"malformed Responses SSE block: {block!r}")
        try:
            event = json.loads(data_lines[0])
        except json.JSONDecodeError as error:
            raise ContractError("Responses stream contained invalid JSON") from error
        event_type = event.get("type")
        if event_type != event_lines[0]:
            raise ContractError("Responses SSE event name differs from JSON type")
        if event.get("sequence_number") != expected_sequence:
            raise ContractError("Responses sequence_number is not contiguous")
        expected_sequence += 1
        if terminal is not None:
            raise ContractError(
                "Responses stream emitted data after its terminal event"
            )
        if event_type == "response.output_text.delta":
            if not isinstance(event.get("delta"), str):
                raise ContractError("Responses output_text delta is not a string")
            content.append(event["delta"])
        elif event_type == "response.reasoning_text.delta":
            if not isinstance(event.get("delta"), str):
                raise ContractError("Responses reasoning delta is not a string")
            reasoning.append(event["delta"])
        elif event_type in {
            "response.completed",
            "response.incomplete",
            "response.failed",
        }:
            value = event.get("response")
            if not isinstance(value, dict):
                raise ContractError("Responses terminal event is missing its Response")
            terminal = value
    if terminal is None or terminal.get("status") not in {"completed", "incomplete"}:
        raise ContractError("Responses stream did not terminate successfully")
    terminal_content, terminal_reasoning = response_text(terminal)
    if "".join(content) != terminal_content or "".join(reasoning) != terminal_reasoning:
        raise ContractError("Responses deltas do not reconstruct terminal output Items")
    require_responses_usage(terminal.get("usage"))
    return terminal_content, terminal_reasoning, terminal


def responses_input_count(
    base_url: str, model: str, text: str, headers: Mapping[str, str] | None,
    effort: str | None = None,
) -> int:
    payload: dict[str, Any] = {"model": model, "input": text}
    if effort is not None:
        payload["reasoning"] = {"effort": qwen4.openai_effort(effort)}
    result = json_response(
        base_url, "POST", "/v1/responses/input_tokens", payload, headers=headers
    )
    count = result.get("input_tokens")
    if result.get("object") != "response.input_tokens" or type(count) is not int or count <= 0:
        raise ContractError("Responses input_tokens returned the wrong shape")
    return count


def exercise(
    base_url: str, model: str, headers: Mapping[str, str] | None = None,
) -> dict[str, Any]:
    is_qwen4 = model == qwen4.MODEL_ID
    models = json_response(base_url, "GET", "/v1/models", headers=headers)
    entries = models.get("data")
    if (
        models.get("object") != "list"
        or not isinstance(entries, list)
        or len(entries) != 1
    ):
        raise ContractError("model-list response has the wrong shape")
    if entries[0].get("id") != model or entries[0].get("owned_by") != "ninfer":
        raise ContractError(
            "model-list response does not identify the configured NInfer model"
        )
    single_model = json_response(base_url, "GET", f"/v1/models/{model}", headers=headers)
    if single_model.get("id") != model:
        raise ContractError("single-model response has the wrong id")

    anthropic_prompt = {
        "model": model,
        "max_tokens": 4,
        "messages": [{"role": "user", "content": "Reply briefly."}],
    }
    if is_qwen4:
        anthropic_prompt["thinking"] = {"type": "disabled"}
    counted = json_response(
        base_url, "POST", "/v1/messages/count_tokens", anthropic_prompt, headers=headers
    )
    input_tokens = counted.get("input_tokens")
    if not isinstance(input_tokens, int) or input_tokens <= 0:
        raise ContractError("count_tokens returned a non-positive input_tokens value")

    messages = [{"role": "user", "content": "Reply with a single short word."}]
    stops = ["__NINFER_SMOKE_UNLIKELY_STOP__"]
    nonstream = openai_nonstream(base_url, model, messages, max_tokens=4, stop=stops, headers=headers)
    message = nonstream["choices"][0]["message"]
    if nonstream["usage"]["completion_tokens"] <= 0:
        raise ContractError("OpenAI request completed without producing a token")
    if not message.get("content") and not message.get("reasoning_content"):
        raise ContractError("OpenAI request completed without publishing output bytes")
    stream_payload = {
        "model": model,
        "messages": messages,
        "max_completion_tokens": 4,
        "temperature": 0,
        "stop": stops,
        "stream": True,
        "stream_options": {"include_usage": True},
    }
    if is_qwen4:
        stream_payload["reasoning_effort"] = qwen4.openai_effort("off")
    streamed = request(base_url, "POST", "/v1/chat/completions", stream_payload, headers=headers)
    content, reasoning, stream_finish, stream_usage = parse_openai_stream(streamed)
    if not content and not reasoning:
        raise ContractError("OpenAI stream completed without publishing output bytes")
    if (
        not 0
        < stream_usage["completion_tokens"]
        <= stream_payload["max_completion_tokens"]
    ):
        raise ContractError("OpenAI stream violated its output token budget")
    if stream_usage["prompt_tokens"] != nonstream["usage"]["prompt_tokens"]:
        raise ContractError("OpenAI input token count changed for the same messages")
    if is_qwen4:
        if (content, reasoning) != (message.get("content") or "", message.get("reasoning_content") or ""):
            raise ContractError("streamed output differs from the non-streaming greedy response")
        if stream_finish != nonstream["choices"][0]["finish_reason"]:
            raise ContractError("streamed finish reason differs from non-streaming output")
        require_greedy_usage_parity(stream_usage, nonstream["usage"])

    responses_input = "Reply with a single short word."
    effort_counts = {
        effort: responses_input_count(base_url, model, responses_input, headers, effort)
        for effort in qwen4.EFFORTS
    } if is_qwen4 else {}
    response_count = (effort_counts["off"] if is_qwen4 else
                      responses_input_count(base_url, model, responses_input, headers))
    response_sync = responses_nonstream(base_url, model, responses_input, store=False, headers=headers)
    response_prompt_tokens, response_output_tokens = require_responses_usage(
        response_sync.get("usage")
    )
    if response_prompt_tokens != response_count:
        raise ContractError("Responses input_tokens differs from generation usage")
    response_stream_payload = {
        "model": model,
        "input": responses_input,
        "max_output_tokens": 16,
        "temperature": 0,
        "store": False,
        "stream": True,
    }
    if is_qwen4:
        response_stream_payload["reasoning"] = {"effort": qwen4.openai_effort("off")}
    response_stream = request(
        base_url, "POST", "/v1/responses", response_stream_payload, headers=headers
    )
    _, _, response_stream_terminal = parse_responses_stream(response_stream)
    streamed_input_tokens, streamed_output_tokens = require_responses_usage(
        response_stream_terminal.get("usage")
    )
    if streamed_output_tokens > response_stream_payload["max_output_tokens"]:
        raise ContractError("Responses stream violated its output token budget")
    if streamed_input_tokens != response_count:
        raise ContractError("Responses stream input count differs from input_tokens")

    stored_response = responses_nonstream(
        base_url, model, "Remember the code word ORCHID. Reply briefly.", store=True, headers=headers
    )
    stored_id = stored_response.get("id")
    if not isinstance(stored_id, str) or not stored_id.startswith("resp_"):
        raise ContractError("stored Response has an invalid id")
    retrieved = json_response(base_url, "GET", f"/v1/responses/{stored_id}", headers=headers)
    if retrieved != stored_response:
        raise ContractError("retrieved Response differs from the created Response")
    input_items = json_response(
        base_url, "GET", f"/v1/responses/{stored_id}/input_items?order=asc", headers=headers
    )
    if input_items.get("object") != "list" or len(input_items.get("data", [])) != 1:
        raise ContractError("Responses input_items list has the wrong shape")
    continuation_input = "What code word was given? Reply with only that word."
    continuation = responses_nonstream(
        base_url,
        model,
        continuation_input,
        store=True,
        previous_response_id=stored_id,
        headers=headers,
    )
    standalone_continuation_count = responses_input_count(
        base_url, model, continuation_input, headers, "off" if is_qwen4 else None
    )
    continuation_prompt_tokens, _ = require_responses_usage(continuation.get("usage"))
    if continuation.get("previous_response_id") != stored_id or (
        continuation_prompt_tokens <= standalone_continuation_count
    ):
        raise ContractError("previous_response_id did not reconstruct stored context")
    continuation_id = continuation.get("id")
    for response_id in (continuation_id, stored_id):
        deleted = json_response(base_url, "DELETE", f"/v1/responses/{response_id}", headers=headers)
        if deleted != {
            "id": response_id,
            "object": "response.deleted",
            "deleted": True,
        }:
            raise ContractError("Responses delete returned the wrong object")

    image_messages = [
        {
            "role": "user",
            "content": [
                {"type": "image_url", "image_url": {"url": _IMAGE_DATA_URI}},
                {"type": "text", "text": "What is visible? Answer briefly."},
            ],
        }
    ]
    image_response = openai_nonstream(base_url, model, image_messages, max_tokens=2, headers=headers)
    image_prompt_tokens, _ = require_usage(
        image_response.get("usage"), "prompt_tokens", "completion_tokens"
    )
    if image_prompt_tokens <= input_tokens:
        raise ContractError(
            "image request did not expand the prompt through the Vision frontend"
        )

    anthropic = json_response(base_url, "POST", "/v1/messages", anthropic_prompt, headers=headers)
    if anthropic.get("type") != "message" or anthropic.get("role") != "assistant":
        raise ContractError("Anthropic response has the wrong envelope")
    if anthropic.get("stop_reason") not in {"end_turn", "max_tokens", "tool_use"}:
        raise ContractError(
            f"invalid Anthropic stop_reason: {anthropic.get('stop_reason')!r}"
        )
    blocks = anthropic.get("content")
    if not isinstance(blocks, list) or not blocks:
        raise ContractError("Anthropic response content is empty")
    anthropic_input_tokens, _ = require_usage(
        anthropic.get("usage"), "input_tokens", "output_tokens"
    )
    if anthropic_input_tokens != input_tokens:
        raise ContractError("Anthropic usage input_tokens differs from count_tokens")

    return {
        "format": "ninfer_serve_contract_v2",
        "model": model,
        "count_tokens": input_tokens,
        "openai_finish_reason": stream_finish,
        "openai_completion_tokens": stream_usage["completion_tokens"],
        "responses_input_tokens": response_prompt_tokens,
        "responses_output_tokens": response_output_tokens,
        "image_prompt_tokens": image_prompt_tokens,
        "anthropic_stop_reason": anthropic["stop_reason"],
        **({"reasoning_input_tokens": effort_counts} if is_qwen4 else {}),
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-url", default="http://127.0.0.1:18080")
    parser.add_argument("--model", default=qwen4.MODEL_ID)
    parser.add_argument("--health-timeout", type=float, default=300.0)
    parser.add_argument("--api-key-file", type=Path)
    args = parser.parse_args()

    base_url = args.base_url.rstrip("/")
    headers = auth_headers(args.api_key_file)
    wait_for_health(base_url, args.health_timeout)
    print(json.dumps(exercise(base_url, args.model, headers), ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
