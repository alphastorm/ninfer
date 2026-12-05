#include "fixtures/durable/store_test.h"

using namespace durable_test;

namespace {
void refuses(const sv::OpenAIResponseStoreSnapshot& snapshot, Reason expected) {
    try {
        (void)sv::encode_response_store_snapshot(snapshot, {65536});
        throw std::logic_error("invalid Responses snapshot encoded");
    } catch (const sv::CheckpointFailure& error) {
        check(error.reason == expected, "malformed snapshot refusal was misclassified");
    }
}
} // namespace

int main() {
    return run([] {
        auto snapshot = durable_test::snapshot();
        auto encoded_media = sv::ContentPart{.kind = sv::ContentKind::Image, .type_raw = "input_image",
            .source = {.kind = ninfer::product::media_acquire::SourceKind::Bytes,
                       .media_type = "image/png", .bytes = {0, 1, 255, 0}}};
        sv::ChatTurn turn{.role = ninfer::ChatRole::Developer, .content = {encoded_media},
            .tool_calls = {{.id = "call", .name = "raw", .arguments_json = "x=> y} not JSON",
                            .kind = ninfer::ToolKind::Custom}},
            .reasoning_content = "reasoning", .content_boundaries = {{.parts = 1, .tool_calls = 1, .reasoning_bytes = 4}},
            .private_cache_boundary_after = true};
        const auto parent = sv::append_openai_response_context(nullptr, {turn});
        snapshot.records.front().context = parent;
        for (unsigned sibling = 0; sibling < 2; ++sibling) {
            auto record = durable_test::record(session, "resp-child-" + std::to_string(sibling), 2 + sibling);
            record.context = sv::append_openai_response_context(parent, {sv::ChatTurn{.role = ninfer::ChatRole::Assistant}});
            record.preserve_thinking = sibling != 0;
            record.previous_response_id = sibling ? "resp-deleted" : "resp-a";
            snapshot.records.push_back(std::move(record));
        }
        snapshot.replay_only = true;
        snapshot.latest_response_id = snapshot.records.back().id;
        const auto encoded = sv::encode_response_store_snapshot(snapshot, {65536});
        try {
            (void)sv::encode_response_store_snapshot(snapshot, {encoded.size() - 1});
            throw std::logic_error("CBOR output exceeded its configured staging limit");
        } catch (const sv::CheckpointFailure& error) {
            check(error.reason == Reason::StagingLimit, "bounded encode lost the staging refusal");
        }
        const auto decoded = sv::decode_response_store_snapshot(std::as_bytes(std::span(encoded)), {65536});
        const auto& first = decoded.records.at(0);
        const auto& second = decoded.records.at(1);
        const auto& third = decoded.records.at(2);
        check(decoded.replay_only && second.context->parent == first.context && third.context->parent == first.context,
              "Responses replay flattened or duplicated shared context");
        check(!first.preserve_thinking && second.preserve_thinking == false && third.preserve_thinking == true &&
              third.previous_response_id == "resp-deleted" && first.response.at("instructions") == "retained",
              "Responses replay lost tri-state thinking, a deleted parent reference or exact envelope");
        const auto& restored = first.context->turns.at(0);
        check(restored.role == ninfer::ChatRole::Developer && restored.content.front().source.bytes == encoded_media.source.bytes &&
              restored.tool_calls.front().arguments_json == "x=> y} not JSON" &&
              restored.tool_calls.front().kind == ninfer::ToolKind::Custom &&
              restored.content_boundaries.front().reasoning_bytes == 4 && restored.private_cache_boundary_after,
              "Responses replay changed typed tools, media, or committed grouping");

        auto wrong = snapshot;
        wrong.records.front().client_session_sha256 = foreign;
        refuses(wrong, Reason::InvalidManifest);
        wrong = snapshot;
        wrong.records.front().previous_response_id = wrong.latest_response_id;
        refuses(wrong, Reason::InvalidManifest);
        wrong = snapshot;
        wrong.records.at(1).id = wrong.records.front().id;
        refuses(wrong, Reason::InvalidManifest);
        wrong = snapshot;
        turn.content.front().source = {.kind = ninfer::product::media_acquire::SourceKind::Path, .value = "external"};
        wrong.records.front().context = sv::append_openai_response_context(nullptr, {turn});
        refuses(wrong, Reason::InvalidManifest);

        auto malformed = Json::from_cbor(encoded);
        malformed["contexts"][0]["parent"] = 1;
        const auto loop = Json::to_cbor(malformed);
        try {
            (void)sv::decode_response_store_snapshot(std::as_bytes(std::span(loop)), {65536});
            throw std::logic_error("cyclic context table decoded");
        } catch (const sv::CheckpointFailure& error) {
            check(error.reason == Reason::InvalidManifest, "cycle refusal misclassified");
        }
        const std::array unbounded{std::byte{0x9b}, std::byte{0xff}, std::byte{0xff}, std::byte{0xff},
            std::byte{0xff}, std::byte{0xff}, std::byte{0xff}, std::byte{0xff}, std::byte{0xff}};
        try {
            (void)sv::decode_response_store_snapshot(unbounded, {65536});
            throw std::logic_error("CBOR container length bypassed the wire bound");
        } catch (const sv::CheckpointFailure& error) {
            check(error.reason == Reason::InvalidManifest, "CBOR bound refusal misclassified");
        }
    });
}
