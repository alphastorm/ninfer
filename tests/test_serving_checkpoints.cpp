#include "fixtures/durable/store_test.h"
#include "serve/http_server.h"
#include "serve/openai_responses.h"
#include "serve/serving_checkpoints.h"
#include "serve/session_checkpoint_service.h"

#include <barrier>
#include <fcntl.h>
#include <thread>

using namespace durable_test;

// The sole synthetic boundary is scheduled generation. The handle has a
// deliberately different request ID and publication order, as after import.
namespace ninfer {
class GenerationHandle::Impl {};
GenerationHandle::GenerationHandle() noexcept = default;
GenerationHandle::~GenerationHandle() = default;
std::uint64_t GenerationHandle::request_id() const noexcept { return 5; }
std::uint64_t runtime::CheckpointEngineAccess::publication_order(const GenerationHandle&) { return 73; }
}

namespace {
struct Native : rt::DurableEngineImport {
    rt::DurableImportResult commit() noexcept override { return {rt::DurableImportState::Imported, Reason::None}; }
    void abort() noexcept override {}
};

struct Live {
    sv::OpenAIResponsesStore responses;
    sv::SessionCheckpointBindings b;
    std::shared_ptr<sv::SessionCheckpointService> service;
    std::vector<std::string> stored;
    bool refuse = false;
    std::string missing_native;
    Live(const std::filesystem::path& root, std::size_t limit = 10)
        : responses(limit, 1U << 20) {
        responses.bind_checkpoints(b);
        b.session_epoch = [](auto) { return rt::DurableSessionEpoch{1}; };
        b.export_session = [this](auto, auto tag, auto& w, const auto&, auto) {
            if (refuse) return rt::DurableExportResult{.reason = Reason::Capacity};
            if (tag == missing_native) return rt::DurableExportResult{.reason = Reason::SessionNotIndexed};
            auto result = stream(w);
            result.captured_epoch = {1};
            return result;
        };
        b.prepare_import = [](const auto&, const auto& reader, const auto&, const auto&, const auto&) {
            validate(reader);
            return rt::DurablePrepareResult{rt::DurablePrepareState::Prepared, Reason::None, std::make_unique<Native>()};
        };
        b.publish_export = [](auto, auto, auto token, const auto& p) { return publish(token,p); };
        b.response_stored = [this](auto s, auto t) {
            if (responses.get_for_session(std::string(t), std::string(s))) stored.emplace_back(t);
        };
        b.engine_progress = [] { return 0; };
        b.response_deleted = [](auto,auto) {};
        b.notify_engine = [] {};
        service = std::make_shared<sv::SessionCheckpointService>(
            sv::SessionCheckpointStore(store_options(root / "store"), identity(), std::make_shared<FileReadQueue>()), b,
            sv::SessionCheckpointServiceOptions{.principal_scope = principal, .shutdown_report = root/"report",
                .shutdown_launch_id = "test-launch", .autosave = false}, sv::emit_checkpoint_receipt);
        responses.on_miss([this](auto s, auto id) { (void)service->restore(s, id, principal, true, true); });
    }
};

void registration_and_tags(bool order_test) {
    Temp tmp;
    Live live(tmp.path);
    std::vector<int> events;
    std::vector<std::string> abandoned;
    auto abandon = [&](auto, auto id) { abandoned.emplace_back(id); };
    {
        std::unique_ptr<sv::ServingCheckpoints> attached;
        unsigned builds = 0;
        const auto attach = [&] {
            sv::ServingCheckpoints::attach(attached, tmp.path/"store", live.responses, [&]{ ++builds; return live.service; },
                [&](auto s){ events.push_back(s ? 1 : -1); }, [&](auto s){ events.push_back(s ? 2 : -2); });
        };
        attach();
        try { attach(); } catch (const std::logic_error&) {}
        check(builds == 1 && !attached->publication(false, session, "not-stored", abandon) &&
              !attached->publication(true, {}, "anonymous", abandon), "repeated construction or tagged ineligible request");
        {
            auto p = attached->publication(true, session, "cancelled", abandon);
            check(p && live.b.publication(session,"cancelled") == sv::CheckpointResponsePublication::Publishing,
                  "submission did not protect publication");
        }
        check(abandoned == std::vector<std::string>{"cancelled"} &&
              live.b.publication(session,"cancelled") == sv::CheckpointResponsePublication::Absent,
              "discarded request left an Engine candidate or publishing record");
        ninfer::GenerationHandle handle;
        auto p = attached->publication(true, session, "resp-private", abandon);
        p->submitted(handle);
        p->put(record(session, p->tag(), handle.request_id()), 16);
        p.reset();
        check(live.stored == std::vector<std::string>{"resp-private"} && abandoned.size() == 1,
              "commit failed to acknowledge the exact addressable response outside the store lock");
        if (order_test) {
            auto latest = live.b.latest_tag(session);
            check(latest && latest->tag == "resp-private" && latest->publication_order == 73,
                  "stored the request ID instead of the submitted handle's order");
        }
    }
    check(events == std::vector<int>{1,2,-2,-1}, "checkpoint registration or teardown repeated/missing");
}

void simultaneous_latest() {
    sv::OpenAIResponsesStore responses(16, 1U << 20);
    sv::SessionCheckpointBindings b;
    responses.bind_checkpoints(b);
    responses.put(record(session, "r-2", 2));
    responses.put(record(session, "r-1", 1));
    // Race the read and write, not an unbounded polling reader against the writer's mutex.
    std::barrier round(2);
    constexpr unsigned end = 67;
    std::thread writer([&] {
        for (unsigned i = 3; i < end; ++i) {
            round.arrive_and_wait();
            responses.put(record(session, "r-"+std::to_string(i), i));
            round.arrive_and_wait();
        }
    });
    bool coherent = true;
    for (unsigned i = 3; i < end; ++i) {
        round.arrive_and_wait();
        const auto t = b.latest_tag(session);
        coherent &= t && (t->publication_order == i-1 || t->publication_order == i) &&
                    t->tag == "r-"+std::to_string(t->publication_order);
        round.arrive_and_wait();
    }
    writer.join();
    check(coherent, "latest combined publication order and tag from different responses");
}

void eviction() {
    Temp tmp;
    Live live(tmp.path, 1);
    sv::ServingCheckpoints attached(live.service, live.responses, [](auto){}, [](auto){});
    const auto before = live.service->terminal_revision();
    live.responses.put(record(session, "old"));
    const auto first = live.service->terminal_revision();
    auto guard = live.b.begin_restore(session);
    auto unnamed = record(foreign, "unnamed");
    unnamed.client_session_sha256.reset();
    live.responses.put(std::move(unnamed));
    const auto second = live.service->terminal_revision();
    check(before < first && first < second && !live.b.latest_tag(session) &&
        guard->commit(snapshot(), nullptr).reason == Reason::StaleRevision,
        "untagged LRU eviction did not invalidate scoped guard and notify pressure");
    check(live.responses.erase_for_session("unnamed", {}) && second < live.service->terminal_revision(),
          "unguarded erase did not notify pressure");
}

void reopens(bool deleting) {
    Temp tmp;
    const auto parent = "resp-secret-parent", child = "resp-secret-child";
    {
        Live live(tmp.path);
        auto a = record(session, parent);
        a.context = sv::append_openai_response_context({}, {{.content={{.text="parent transcript",.type_raw="text"}}}});
        live.responses.put(a);
        auto next = record(session, child, 2);
        next.context = sv::append_openai_response_context(a.context, {{.content={{.text="answer",.type_raw="text"}}}});
        next.previous_response_id = parent;
        live.responses.put(std::move(next));
        check(live.service->save(session).at("committed"), "seed disk generation");
    }
    {
        Live live(tmp.path);
        if (deleting) {
            check(!live.service->erase_response(foreign,parent).erased &&
                   live.service->erase_response(session,parent).erased, "DELETE lost private disk-only authority");
        } else {
            sv::OpenAIResponsesPromptRequest req;
            req.generation.client_session_sha256 = session;
            req.previous_response_id = child;
            req.input_turns.push_back({.content={{.text="continue",.type_raw="text"}}});
            const auto prompt = sv::resolve_openai_responses_prompt(req, live.responses, "resp-next", true);
            check(prompt.parent && prompt.generation.messages.front().content.front().text == "parent transcript",
                  "cold previous_response_id did not restore retained history");
            check(!live.b.latest_tag(session), "restored historical order became a local submission clock");
        }
    }
    if (deleting) {
        Live live(tmp.path);
        check(!live.responses.find_or_restore(parent,session) && live.responses.find_or_restore(child,session) &&
              !live.responses.get_for_session(parent,session), "restart resurrected deleted parent or lost descendant");
        // A disk-only child must not be moved ahead of its still-live parent
        // when another leaf is deleted. Preserve a real local Engine clock too.
        auto p = record(foreign,"p",93);
        live.responses.put(p);
        auto c = record(foreign,"c",94);
        c.previous_response_id = p.id;
        live.responses.put(c);
        live.responses.put(record(foreign,"remove",95));
        check(live.service->save(foreign).at("committed"), "could not stage mixed lineage");
        check(live.responses.erase_for_session("c",foreign), "fixture eviction missed child");
        live.responses.put(record(foreign,"new",96));
        check(live.service->erase_response(foreign,"remove").erased && live.responses.get_for_session("c",foreign) &&
              live.b.latest_tag(foreign)->publication_order == 96, "mixed RAM/disk lineage or native order was lost");
        live.missing_native = "c";
        check(live.service->erase_response(foreign,"new").erased && live.b.snapshot(foreign)->replay_only &&
              !live.b.latest_tag(foreign), "native absence did not mark the actual published replay survivor");
    }
    if (deleting) {
        Live live(tmp.path);
        check(!live.responses.find_or_restore("new",foreign) && live.responses.find_or_restore("c",foreign) &&
              live.b.snapshot(foreign)->replay_only, "reopen lost the replay marker or resurrected the endpoint");
    }
}

struct Redirect {
    int previous;
    explicit Redirect(const std::filesystem::path& path) : previous(::dup(STDERR_FILENO)) {
        auto fd = ::open(path.c_str(), O_WRONLY|O_CREAT|O_TRUNC, 0600);
        check(previous >= 0 && fd >= 0 && ::dup2(fd, STDERR_FILENO) >= 0, "cannot redirect sink");
        ::close(fd);
    }
    ~Redirect() { ::dup2(previous, STDERR_FILENO); ::close(previous); std::clearerr(stderr); }
};

void replay_eviction(bool continue_by_id) {
    Temp tmp;
    {
        Live live(tmp.path);
        for (const auto& [id, order] : {std::pair{"a",1}, {"b",2}, {"removed",3}})
            live.responses.put(record(session,id,order));
        live.missing_native = "b";
        check(live.service->erase_response(session,"removed").erased, "seed replay generation");
    }
    for (const bool newer : {false,true}) {
        Live live(tmp.path,2);
        check(live.responses.find_or_restore("b",session) && live.b.snapshot(session)->replay_only,
              "reopen replay generation");
        check(bool(live.responses.get_for_session("a",session)), "scoped GET failed");
        auto other = record(foreign,"other");
        other.client_session_sha256.reset();
        live.responses.put(std::move(other));
        check(!live.responses.get_for_session("b",session) && live.responses.get_for_session("a",session),
              "ordinary eviction missed marker");
        if (continue_by_id) {
            check(live.responses.erase_for_session("other",{}),"unrelated row did not free space");
            sv::OpenAIResponsesPromptRequest req;
            req.generation.client_session_sha256 = session;
            req.previous_response_id = "b";
            req.input_turns.push_back({.content={{.text="continue",.type_raw="text"}}});
            const auto prompt = sv::resolve_openai_responses_prompt(req,live.responses,"next",true);
            const auto restored = live.b.snapshot(session);
            check(prompt.generation.messages.back().content.front().text=="continue" && restored &&
                  restored->replay_only && restored->latest_response_id=="b" && restored->records.size()==2,
                  "continuation did not replenish authenticated replay endpoint");
            return;
        }
        if (newer) live.responses.put(record(session,"new",99));
        live.refuse = true;
        check(live.service->final_save() == !newer, "incorrect final coverage after replay marker eviction");
    }
}

void receipts() {
    Temp tmp;
    Live live(tmp.path);
    live.responses.put(record(session, "secret-response"));
    {
        Redirect redirect(tmp.path/"receipt");
        check(live.service->save(session).at("committed"), "receipt save failed");
    }
    const auto raw = read(tmp.path/"receipt");
    const auto value = Json::parse(raw);
    check(raw.ends_with("\n") && std::count(raw.begin(),raw.end(),'\n') == 1 &&
          value.at("schema") == "ninfer-durable-operation/1" && value.at("committed") &&
          raw.find(session) == raw.npos && raw.find("secret-response") == raw.npos &&
          raw.find(bearer) == raw.npos && raw.find("retained") == raw.npos, "receipt exposed request material");
    Redirect redirect("/dev/full");
    check(!sv::emit_checkpoint_receipt(value), "failed receipt delivery acknowledged");
}

void final_save() {
    for (bool fail : {true,false}) {
        Temp tmp;
        Live live(tmp.path);
        bool drained = false;
        int code = sv::serving_exit_status(true, live.service.get(), [&]{
            live.responses.put(record(session,"final-response"));
            live.refuse = fail;
            drained = true;
        });
        auto report = Json::parse(read(tmp.path/"report"));
        check(drained && (code != 0) == fail && report.at("complete") == !fail &&
              report.at("refused") == (fail ? 1 : 0) && report.at("launch_id") == "test-launch",
              "Stop reported success without a drained, saved and verified session");
    }
}

void routes(bool active) {
    Temp tmp;
    std::unique_ptr<Live> live;
    std::unique_ptr<sv::ServingCheckpoints> attachment;
    sv::OpenAIResponsesStore ordinary(10, 1U<<20);
    if (active) live = std::make_unique<Live>(tmp.path);
    else {
        const ninfer::product::ServeOptions options;
        sv::ServingCheckpoints::attach(attachment, options.checkpoint_directory, ordinary,
            [&]{ live = std::make_unique<Live>(tmp.path); return live->service; },
            [](auto){ throw std::logic_error("registered handler without directory"); },
            [](auto){ throw std::logic_error("registered oracle without directory"); });
        ordinary.put(record(session,"ram-only"));
        check(!live && !attachment && ordinary.find_or_restore("ram-only",session) &&
              !ordinary.find_or_restore("other",session), "ordinary Responses became durable");
    }
    httplib::Server http;
    const std::string key(bearer);
    sv::register_api_auth(http,key);
    sv::register_checkpoint_routes(http,live ? live->service.get() : nullptr);
    http.set_exception_handler([](const auto&, auto& res, auto ep){
        try { std::rethrow_exception(ep); }
        catch (const sv::ApiException& error) { sv::write_openai_error(res,error.error()); }
    });
    const int port = http.bind_to_any_port("127.0.0.1");
    check(port>0,"bind route test");
    std::jthread thread([&](std::stop_token stop){
        std::stop_callback cancel(stop,[&]{http.stop();});
        http.listen_after_bind();
    });
    http.wait_until_ready();
    httplib::Client client("127.0.0.1",port);
    std::string route = "/v1/ninfer/checkpoints";
    check(client.Get(route+"/status")->status == 401, "anonymous checkpoints route");
    client.set_default_headers({{"Authorization","Bearer "+key},{"X-NInfer-Session",session}});
    auto status = client.Get(route+"/status");
    check(status && status->get_header_value("Cache-Control")=="no-store", "cacheable checkpoint status");
    if (active) {
        live->responses.put(record(session,"resp-save"));
        check(status->status==200 && Json::parse(status->body).at("state")=="missing" &&
              client.Post(route,Json{{"session_sha256",foreign}}.dump(),"application/json")->status==400 &&
              client.Post(route,Json{{"session_sha256",session}}.dump(),"application/json")->status==200 &&
              Json::parse(client.Get(route+"/"+session+"/status")->body).at("state")=="available" &&
              Json::parse(client.Delete(route+"/"+session)->body).at("state")=="deleted" &&
              Json::parse(client.Delete(route)->body).at("state")=="missing", "checkpoint route lifecycle failed");
    } else {
        check(status->status==503 && Json::parse(status->body).at("error").at("code")=="checkpoints_unavailable" &&
              sv::serving_exit_status(true,nullptr,[]{throw std::logic_error("unexpected Engine drain");})==0 &&
              std::filesystem::is_empty(tmp.path), "disabled checkpoints created output or changed Stop");
    }
}
}

int main(int argc,char** argv) {
    return run([&] {
        const std::string_view name = argc > 1 ? argv[1] : "registration";
        if (name == "registration" || name == "tags" || name == "order") registration_and_tags(name == "order");
        else if (name == "latest") simultaneous_latest();
        else if (name == "eviction") eviction();
        else if (name == "replay_eviction" || name == "replay_continuation") replay_eviction(name == "replay_continuation");
        else if (name == "restore" || name == "delete") reopens(name == "delete");
        else if (name == "receipts") receipts();
        else if (name == "stop") final_save();
        else if (name == "routes" || name == "neutral") routes(name == "routes");
        else throw std::invalid_argument("unknown test");
    });
}
