"""Classify public mutation entry points, then execute the cross-boundary fault histories."""
from collections import Counter
from pathlib import Path
import re
import subprocess
import sys


def public_methods(header, cls):
    source = re.sub(r"//[^\n]*|/\*.*?\*/", "", header.read_text(), flags=re.S)
    body = source[re.search(rf"\bclass {cls}\b[^;{{]*{{", source).end():]
    # One public declaration at a time. Inline bodies end declarations too;
    # default arguments, including {} and function signatures, do not.
    names = []
    public = False
    start = parens = braces = 0
    for i, ch in enumerate(body):
        if not parens and not braces:
            if ch == "}":
                break
            if ch == ":" and (access := body[start:i].strip()) in {"public", "private", "protected"}:
                public = access == "public"
                start = i + 1
                continue
        parens += (ch == "(") - (ch == ")")
        braces += (ch == "{") - (ch == "}")
        if parens or braces or ch not in ";}":
            continue
        decl = body[start:i + 1].strip()
        start = i + 1
        if not public or decl.startswith(("using ", "class ", "struct ", "enum class ")) or decl == ";":
            continue
        match = re.search(r"(~?\w+)\s*\(", decl)
        if not match:
            raise ValueError(f"unclassified declaration: {decl}")
        names.append(match[1])
    return Counter(names)


# Read-only getters cannot change a verdict. Pin/attest/quarantine and load are
# NOT getters for this purpose. The other groups name the behavioural witnesses.
surfaces = {
    "ReclaimableSessionOracle": ("runtime/contract/durable_engine_api", {
        "lifecycle": "~ReclaimableSessionOracle",
        "descriptor_pressure and descriptor_mixed": "pin_recoverable",
    }),
    "ReclaimableSessionProof": ("runtime/contract/durable_engine_api", {
        "lifecycle and metadata": "~ReclaimableSessionProof reader expected_stats limits fingerprint",
        "descriptor_pressure and guarded release": "attest try_guard_current",
    }),
    "CheckpointTerminalSignal": ("session_checkpoint_store", {
        "lifecycle and getters": "listen disconnect revision storage publication",
        "confirmation_surface and explicit_handoff": "publish",
    }),
    "AutomaticCheckpointQueue": ("automatic_checkpoint_queue", {
        "lifecycle and getters": "AutomaticCheckpointQueue ~AutomaticCheckpointQueue stopping allows_pressure_loss",
        "sse_stop_insert": "guard_response_insert",
        "explicit_handoff": "published",
        "mixed_pinned_refusal": "save_before_eviction invalidate_saved",
        "orphan_retry and partial_unlink": "progress_changed",
        "publication, supersession and drain": "completed_turn request_stop drain",
    }),
    "SessionCheckpointStore": ("session_checkpoint_store", {
        "lifecycle and getters": "SessionCheckpointStore identity limits terminal may_hold",
        "confirmation_surface": "load load_exact status pin_recoverable",
        "gc_refusal and mutation_orders": "save erase collect_garbage",
        "rejected_native_proof_reexports": "quarantine",
    }),
    "SessionCheckpointService": ("session_checkpoint_service", {
        "lifecycle and getters": "SessionCheckpointService ~SessionCheckpointService terminal_revision allows_pressure_loss stopping",
        "sse_stop_insert": "guard_response_insert",
        "confirmation_surface": "save status restore erase_response pin_recoverable",
        "terminal_revision and mutation_orders": "erase response_stored publication_changed storage_changed",
        "capacity_feedback and slot_revision": "engine_progress_changed save_before_eviction",
        "invalidate_full": "invalidate_saved",
        "ingress_stop": "request_stop",
        "eviction_before_ack and eviction_after_ack": "observe_responses",
        "late_proof_detach": "detach",
        "shutdown_reconciles_eviction": "final_save",
    }),
}

root = Path(__file__).resolve().parents[1]
for cls, (stem, groups) in surfaces.items():
    path = root / "src" / (stem if "/" in stem else "serve/" + stem)
    observed = public_methods(path.with_suffix(".h"), cls)
    classified = Counter(name for group in groups.values() for name in group.split())
    if observed != classified:
        sys.exit(f"{cls}: unclassified={observed-classified}, missing={classified-observed}")
fact_histories = {
    "Proof": ("confirmation_surface", "descriptor_pressure", "descriptor_mixed", "exact_tag_descriptor"),
    "Answer": ("explicit_handoff",),
    "Slot": ("mixed_pinned_refusal",),
    "Storage": ("orphan_retry", "pre_pointer_scratch", "partial_unlink", "reopened_scratch", "reopened_partial_scratch"),
    "Publication": ("terminal_revision",),
}
signal = (root / "src/serve/session_checkpoint_store.h").read_text()
facts = re.search(r"enum class Fact\s*\{([^}]*)\}", signal)[1]
if {name.strip() for name in facts.split(",") if name.strip()} != fact_histories.keys():
    sys.exit("checkpoint terminal fact has no classified history")
for histories in fact_histories.values():
    for history in histories:
        subprocess.run([sys.argv[1], history], check=True)
