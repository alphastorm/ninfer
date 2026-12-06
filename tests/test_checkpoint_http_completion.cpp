#include "fixtures/durable/file_faults.h"
#include "fixtures/durable/store_test.h"
#include "product/media_acquire/acquire.h"
#include "serve/http_server.h"
#include "serve/session_checkpoint_service.h"

#include <spdlog/logger.h>
#include <spdlog/sinks/null_sink.h>
#include <semaphore>
#include <signal.h>
#include <sys/socket.h>

using namespace durable_test;
namespace durable_test {
extern std::vector<ninfer::OwnedMedia> consumed;
extern std::uint64_t completions;
}
namespace media = ninfer::product::media_acquire;

// Observe the provider entering the real DAG lock, without moving its
// cancellation check or relying on a sleep to place the disconnect.
static thread_local pthread_mutex_t* put_mutex = nullptr;
static std::binary_semaphore at_put{0};
extern "C" int __real_pthread_mutex_lock(pthread_mutex_t*);
extern "C" int __wrap_pthread_mutex_lock(pthread_mutex_t* m) {
    if (put_mutex == m) {
        put_mutex = nullptr;
        at_put.release();
    }
    return __real_pthread_mutex_lock(m);
}

// The production fetcher disallows private networks. Permit exactly the test
// server's bound URL in this executable, without external DNS or egress.
namespace {
std::string fixture_url;
constexpr std::string_view image_data =
    "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAAAAAA6fptVAAAACklEQVR4nGP4"
    "DwABAQEAsTj2FAAAAABJRU5ErkJggg==";
}
extern "C" std::vector<std::uint8_t> real_acquire(const media::Source&, const media::Policy&)
    asm("__real__ZN6ninfer7product13media_acquire13acquire_bytesERKNS1_6SourceERKNS1_6PolicyE");
extern "C" std::vector<std::uint8_t> local_acquire(const media::Source&, const media::Policy&)
    asm("__wrap__ZN6ninfer7product13media_acquire13acquire_bytesERKNS1_6SourceERKNS1_6PolicyE");
extern "C" std::vector<std::uint8_t> local_acquire(const media::Source& src, const media::Policy& policy) {
    if (src.kind != media::SourceKind::Url) return real_acquire(src,policy);
    check(src.value == fixture_url, "unexpected external URL");
    auto local = policy;
    local.allow_private_network = true;
    return real_acquire(src,local);
}

namespace {
ninfer::product::ServeOptions options() {
    ninfer::product::ServeOptions o;
    o.api_key = bearer;
    o.launch.engine.enable_vision = true;
    o.launch.engine.max_pending_requests = 2;
    o.launch.engine.max_concurrency = 1;
    return o;
}
struct Server {
    sv::HttpServer http{options(), std::make_shared<spdlog::logger>("completion",std::make_shared<spdlog::sinks::null_sink_mt>())};
    sv::GenerationService generation{options()};
    sv::SessionCheckpointStore store;
    std::string endpoint;
    int port;
    std::jthread listener;
    explicit Server(const std::filesystem::path& root, std::function<void()> notify = []{},
                    httplib::Server::Handler after_route = {})
        : store(store_options(root/"store"),identity(),std::make_shared<FileReadQueue>()) {
        auto& responses = http.openai_responses_store_;
        sv::SessionCheckpointBindings b;
        responses.bind_checkpoints(b);
        b.session_epoch = [](auto){return rt::DurableSessionEpoch{1};};
        b.export_session = [&](auto, auto tag, auto& w, const auto&, auto) {
            if (endpoint != tag) return rt::DurableExportResult{.reason=Reason::TagMismatch};
            return stream(w);
        };
        b.publish_export = [](auto,auto,auto epoch,const auto& f){return publish(epoch,f);};
        b.prepare_import = [](const auto&,const auto&,const auto&,const auto&,const auto&){
            return rt::DurablePrepareResult{};
        };
        b.response_stored = [&](auto,auto tag){endpoint = tag;};
        b.response_deleted = [&](auto digest,auto tag){if (digest==session && endpoint==tag) endpoint.clear();};
        b.notify_engine = std::move(notify);
        b.engine_progress = []{return 0;};
        auto service = std::make_shared<sv::SessionCheckpointService>(store,std::move(b),
            sv::SessionCheckpointServiceOptions{.principal_scope=principal,.shutdown_report=root/"report",
                .shutdown_launch_id="http-test",.autosave=false}, [](const auto&){return true;});
        generation.checkpoints_ = std::make_unique<sv::ServingCheckpoints>(service,responses,[](auto){},[](auto){});
        responses.on_miss([service](auto s,auto id){ (void)service->restore(s,id,principal,true,true); });
        http.service_ = &generation;
        http.public_model_id_ = "test";
        sv::register_checkpoint_routes(http.server_,service.get());
        if (after_route) http.server_.set_post_routing_handler(std::move(after_route));
        port = http.server_.bind_to_any_port("127.0.0.1");
        check(port > 0,"could not bind HTTP fixture");
        listener = std::jthread([&]{http.server_.listen_after_bind();});
        http.server_.wait_until_ready();
    }
    ~Server() { http.stop(); } // listener joins before the other members are destroyed
    httplib::Client client(const std::string& digest = session) const {
        httplib::Client c("127.0.0.1",port);
        c.set_default_headers({{"Authorization","Bearer "+std::string(bearer)},{"X-NInfer-Session",digest}});
        return c;
    }
    std::string create(Json input, std::string parent = {}) {
        Json body{{"model","test"},{"input",std::move(input)},{"store",true}};
        if (!parent.empty()) body["previous_response_id"] = parent;
        const auto r = client().Post("/v1/responses",body.dump(),"application/json");
        if (!r || r->status != 200) throw std::runtime_error("create failed: "+(r ? r->body : "no response"));
        return Json::parse(r->body).at("id");
    }
};

void media_completion(bool url) {
    Temp tmp;
    auto server = std::make_unique<Server>(tmp.path);
    // Use a separate, credential-free, local image listener: public media
    // acquisition must not forward the Responses bearer token.
    httplib::Server images;
    images.new_task_queue = []{return new httplib::ThreadPool(1);};
    const auto png = real_acquire({.kind=media::SourceKind::Data,.value=std::string(image_data)},{});
    std::atomic<unsigned> fetches{0};
    images.Get("/image",[&](const auto&,auto& res){
        res.set_content(++fetches == 1 ? std::string(png.begin(),png.end()) : "changed","image/png");
    });
    const int port = images.bind_to_any_port("127.0.0.1");
    std::jthread image_server([&](std::stop_token stop){
        std::stop_callback shutdown(stop,[&]{images.stop();});
        images.listen_after_bind();
    });
    images.wait_until_ready();
    fixture_url = "http://127.0.0.1:"+std::to_string(port)+"/image";
    const auto source = url ? fixture_url : std::string(image_data);
    Json image{{"type","input_image"},{"image_url",source},{"detail","auto"}};
    const std::string parent = server->create(Json::array({Json{{"role","user"},{"content",Json::array({image})}}}));
    check(consumed.size()==1 && consumed.front().bytes == png,
          "production acquisition did not deliver the expected Engine bytes");
    auto client = server->client();
    const auto saved = client.Post("/v1/ninfer/checkpoints",Json{{"session_sha256",session}}.dump(),"application/json");
    if (!saved || saved->status != 200) throw std::runtime_error("authenticated image save failed: "+(saved ? saved->body : "no response"));
    const auto child = server->create("continue",parent);
    const auto removed = client.Delete("/v1/responses/"+child);
    check(removed && removed->status == 200,"DELETE image replacement failed");
    {
        const auto loaded = server->store.load(session,parent);
        check(loaded.checkpoint && loaded.checkpoint->origin_authenticated,"missing authenticated image replacement");
        const auto& row = loaded.checkpoint->responses.records.front();
        const auto turns = sv::flatten_openai_response_context(row.context);
        const auto& part = turns.front().content.front();
        check(part.source.kind==media::SourceKind::Bytes && part.source.bytes==consumed.front().bytes &&
              part.source.media_type==consumed.front().media_type && part.image_resize_policy==consumed.front().image_resize_policy &&
              row.input_items.front().at("content").front().at("image_url")==source,"durable image differs from Engine or public item");
    }
    server.reset();
    Server cold(tmp.path);
    cold.create("last",parent); // First request resolves the replay-only parent from disk.
    check(consumed.size()==1 && consumed.front().bytes==png && fetches==(url ? 1 : 0),
          "cold continuation did not use the original acquired image");
    cold.http.stop();
    check(cold.generation.finish_serving(true)==0 && Json::parse(read(tmp.path/"report")).at("saved")==1,
          "uncovered final image save failed");
}

void sse_disconnect() {
    Temp tmp;
    Server server(tmp.path);
    const auto previous = server.create("first");
    auto completed_before = completions;
    bool barrier = false;
    {
        httplib::Request req;
        req.is_connection_closed = []{return false;};
        req.set_header("X-NInfer-Session",session);
        req.body = R"({"model":"test","input":"next","store":true,"stream":true})";
        httplib::Response res;
        server.http.handle_responses(req,res);
        check(bool(res.content_provider_), "stream was not admitted");
        int sockets[2];
        check(::socketpair(AF_UNIX,SOCK_STREAM,0,sockets)==0,"socketpair failed");
        httplib::DataSink sink;
        sink.is_writable = []{return true;};
        sink.done = []{};
        sink.write = [&](const char* data,std::size_t size) {
            if (std::string_view(data,size).find("response.output_item.done") != std::string_view::npos) {
                check(completions == completed_before+1,"pre-terminal barrier preceded Engine completion");
                ::shutdown(sockets[1],SHUT_RDWR);
                barrier = true;
            }
            return ::send(sockets[0],data,size,MSG_NOSIGNAL)==static_cast<ssize_t>(size);
        };
        const bool delivered = res.content_provider_(0,0,sink);
        ::close(sockets[0]);
        ::close(sockets[1]);
        check(barrier && !delivered,"provider did not see pre-terminal transport failure");
    }
    check(server.endpoint==previous,"failed pre-terminal write superseded previous native endpoint");
    check(server.generation.checkpoints()->save(session).at("committed") &&
          server.store.load(session).checkpoint->responses.records.size()==1,"failed stream became durable");
}

void sse_retain_boundary(bool before) {
    Temp tmp;
    Server server(tmp.path);
    const auto previous = server.create("first");
    auto& responses = server.http.openai_responses_store_;
    sv::SessionCheckpointBindings b;
    responses.bind_checkpoints(b);
    responses.put(record(foreign,"unrelated"));
    auto deletion = b.begin_delete(foreign,"unrelated");
    check(deletion->prepare(nullptr).found,"unrelated DELETE did not stage");
    int sockets[2];
    check(::socketpair(AF_UNIX,SOCK_STREAM,0,sockets)==0,"socketpair failed");
    bool preterminal = false, delivered = true, closed = false;
    {
        httplib::Request req;
        req.is_connection_closed = []{return false;};
        req.set_header("X-NInfer-Session",session);
        req.body = R"({"model":"test","input":"next","store":true,"stream":true})";
        httplib::Response res;
        server.http.handle_responses(req,res);
        check(bool(res.content_provider_),"stream was not admitted");
        httplib::DataSink sink;
        sink.is_writable = [&]{return httplib::detail::is_socket_alive(sockets[0]);};
        sink.done = []{};
        sink.write = [&](const char* data,std::size_t size) {
            const std::string_view frame(data,size);
            if (!before && frame.find("response.completed") != frame.npos)
                closed = ::shutdown(sockets[1],SHUT_RDWR)==0;
            const auto sent = ::send(sockets[0],data,size,MSG_NOSIGNAL);
            if (sent==static_cast<ssize_t>(size) && frame.find("response.output_item.done") != frame.npos) {
                preterminal = true;
                if (before) put_mutex = responses.mutex_.native_handle();
            }
            return sent==static_cast<ssize_t>(size);
        };
        std::binary_semaphore start{0};
        std::jthread provider([&]{start.acquire(); delivered = res.content_provider_(0,0,sink);});
        if (before) {
            const auto result = deletion->commit(false,[&] {
                start.release();
                if (at_put.try_acquire_for(std::chrono::seconds(3)))
                    closed = ::shutdown(sockets[1],SHUT_RDWR)==0;
                return rt::DurablePublicationResult{rt::DurableExportState::Exported,Reason::None};
            });
            check(result.reason==Reason::None,"unrelated DELETE failed");
        } else start.release();
    }
    ::close(sockets[0]);
    ::close(sockets[1]);
    check(preterminal && closed && !delivered,"disconnect did not reach the retention boundary");
    check((server.endpoint==previous)==before,before ? "close during DAG lock wait superseded previous endpoint"
                                                   : "close after insertion abandoned stored endpoint");
    check(server.generation.checkpoints()->save(session).at("committed"),"surviving endpoint was not saveable");
    auto saved = server.store.load(session,server.endpoint).checkpoint;
    check(saved && saved->responses.latest_response_id==server.endpoint &&
          saved->responses.records.size()==(before ? 1U : 2U),"wrong durable endpoint after disconnect");
}

std::binary_semaphore at_delete_sync{0}, finish_delete{0};
thread_local bool handling_stop = false;

int hold_delete_sync(Fault op, std::string_view path) {
    // Last-row DELETE moved current to its tombstone. Its next directory
    // fsync is still inside the real Responses transaction's DAG lock.
    if (op==Fault::Sync && path.ends_with(foreign)) {
        at_delete_sync.release();
        finish_delete.acquire();
    }
    return 0;
}

enum class StopAt { DagWait, PeerProbe, TerminalWrite };

void sse_stop_latch(StopAt boundary) {
    Temp tmp;
    std::binary_semaphore parked{0}, resume{0}, notifying{0}, finish_stop{0};
    bool connected = false;
    Server server(tmp.path, [&]{
        if (handling_stop) { notifying.release(); finish_stop.acquire(); }
    }, [&](const httplib::Request& req, httplib::Response& res) {
        if (req.path!="/v1/responses" || !res.is_chunked_content_provider_) return;
        if (boundary==StopAt::DagWait) {
            // Admission (including begin_publication) has finished. Hold the
            // provider until DELETE owns the DAG, then observe its put attempt.
            put_mutex = server.http.openai_responses_store_.mutex_.native_handle();
            parked.release();
            resume.acquire();
            return;
        }
        res.content_provider_ = [&, provide=std::move(res.content_provider_)](
            auto offset, auto length, httplib::DataSink& sink) {
            httplib::DataSink fenced;
            fenced.done = sink.done;
            fenced.write = [&](const char* data, std::size_t size) {
                const std::string_view frame(data,size);
                if (boundary==StopAt::PeerProbe && frame.starts_with("event: response.output_item.done\n"))
                    put_mutex = server.http.openai_responses_store_.mutex_.native_handle();
                if (boundary==StopAt::TerminalWrite && frame.starts_with("event: response.completed\n")) {
                    parked.release(); // Row inserted and acknowledged, terminal not written.
                    resume.acquire();
                }
                return sink.write(data,size);
            };
            fenced.is_writable = [&] {
                // This provider's DAG lock attempt has returned: fence the
                // actual peer probe under the lock, not the earlier check.
                if (boundary==StopAt::PeerProbe && at_put.try_acquire()) {
                    parked.release();
                    resume.acquire();
                    return connected = sink.is_writable();
                }
                return sink.is_writable();
            };
            return provide(offset,length,fenced);
        };
    });
    const auto previous = server.create("first");
    std::string frames;
    std::jthread peer([&]{
        (void)server.client().Post("/v1/responses", {},
            R"({"model":"test","input":"next","store":true,"stream":true})", "application/json",
            [&](const char* data, std::size_t size) { frames.append(data,size); return true; });
    });
    std::jthread deletion;
    bool deleted = false;
    parked.acquire();
    if (boundary==StopAt::DagWait) {
        check(save(server.store,snapshot(foreign,"unrelated")).committed(),"could not seed unrelated disk row");
        hook.store(hold_delete_sync);
        deletion = std::jthread([&]{
            const auto r = server.client(foreign).Delete("/v1/responses/unrelated");
            deleted = r && r->status==200;
        });
        at_delete_sync.acquire();
        resume.release();
        at_put.acquire();
    }

    std::binary_semaphore listening{0};
    std::jthread monitor([&]{
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals,SIGTERM);
        check(pthread_sigmask(SIG_BLOCK,&signals,nullptr)==0,"block SIGTERM in Stop monitor");
        listening.release();
        int received = 0;
        check(sigwait(&signals,&received)==0 && received==SIGTERM,"Stop monitor did not receive SIGTERM");
        handling_stop = true;
        server.http.stop();
    });
    listening.acquire();
    check(pthread_kill(monitor.native_handle(),SIGTERM)==0,"signal Stop monitor");
    notifying.acquire();
    const bool latch_only = !server.generation.checkpoints()->allows_pressure_loss() && !server.generation.draining_.load();
    if (boundary==StopAt::DagWait) {
        finish_delete.release();
        deletion.join();
        hook.store(nullptr);
    } else resume.release();
    peer.join();
    finish_stop.release();
    monitor.join();
    server.listener.join();
    check(latch_only,"provider resumed outside the Stop latch interval");
    if (boundary==StopAt::DagWait) check(deleted,"unrelated DELETE failed");
    if (boundary==StopAt::PeerProbe) check(connected,"peer disconnected during final probe");
    check(frames.starts_with("event: response.created\ndata: ") &&
          frames.find("event: response.output_item.done")!=frames.npos,"missing pre-terminal SSE delivery");
    const auto first = frames.find("data: ")+6;
    const std::string id = Json::parse(frames.substr(first,frames.find('\n',first)-first)).at("response").at("id");
    const bool retained = boundary==StopAt::TerminalWrite;
    const auto& survivor = retained ? id : previous;
    check(server.generation.finish_serving(true)==0,"final save failed");
    auto& responses = server.http.openai_responses_store_;
    const bool inserted = bool(responses.get_for_session(id,session));
    const bool acknowledged = server.endpoint==id;
    const bool persisted = bool(server.store.load(session,id).checkpoint);
    check(inserted==retained && acknowledged==retained && persisted==retained,
          "Stop boundary: inserted="+std::to_string(inserted)+" acknowledged="+std::to_string(acknowledged)+
          " persisted="+std::to_string(persisted));
    const auto disk = server.store.load(session,survivor).checkpoint;
    check(server.endpoint==survivor && responses.get_for_session(survivor,session) &&
          disk && disk->origin_authenticated && disk->responses.latest_response_id==survivor &&
          (frames.find("event: response.completed")!=frames.npos)==retained,
          "Stop lost the surviving endpoint or delivered the wrong terminal frame");
}
}

int main(int argc,char** argv) {
    return run([&]{
        const std::string_view name = argc>1 ? argv[1] : "media_data";
        if (name=="sse_disconnect") sse_disconnect();
        else if (name=="sse_retain_boundary") {
            sse_retain_boundary(false);
            sse_retain_boundary(true);
        }
        else if (name=="sse_stop_latch") {
            sse_stop_latch(StopAt::DagWait);
        }
        else if (name=="sse_stop_insert") {
            sse_stop_latch(StopAt::TerminalWrite);
            sse_stop_latch(StopAt::PeerProbe);
        }
        else media_completion(name=="media_url");
    });
}
