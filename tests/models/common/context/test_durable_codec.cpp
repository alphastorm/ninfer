#include "models/common/context/durable_codec.h"
#include "models/common/context/durable_layout.h"
#include "models/common/context/snapshot.h"
#include "core/sha256.h"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <unistd.h>

namespace { thread_local std::ptrdiff_t fail_at=-1; }
void* operator new(std::size_t n) {
    if(fail_at>=0 && fail_at--==0) throw std::bad_alloc();
    if(auto ptr=std::malloc(std::max<std::size_t>(1,n))) return ptr;
    throw std::bad_alloc();
}
void operator delete(void* ptr) noexcept {std::free(ptr);}
void operator delete(void* ptr,std::size_t) noexcept {std::free(ptr);}

namespace {
using namespace ninfer;
using namespace ninfer::runtime;
using namespace ninfer::models::context;
namespace codec=ninfer::models::context::durable;
void check(bool ok,const char* why) {if(!ok) throw std::runtime_error(why);}
template<class F> void rejects(F f,DurableReason reason=DurableReason::InvalidIndex) {
    try { f(); } catch(const codec::Error& e) {check(e.reason==reason,e.what()); return;}
    throw std::runtime_error("invalid input accepted");
}
DurableNativeLayout layout() {
    DurableNativeLayout l{.continuation_codec="qwen4-checkpoint-set/1",.state_bytes=256,.state_alignment=16,
        .state_fields={{"sample_hidden","bf16",{4,1,1,1},1,16,16,8,16}}};
    l.pools.push_back({.pool_id=0,.name="main",.storage_type="int8",.layers=1,.tokens_per_page=64,
        .kv_heads=2,.head_dim=1,.page_bytes=1024,.host_serialization_stride=1024,.alignment=16,
        .planes={{"key",0,"u8",1,2,1,0,1,64,16},{"value",0,"i8",1,2,1,128,1,64,16},
        {"key_scale",0,"fp16",1,2,1,256,2,128,16},{"value_scale",0,"fp16",1,2,1,512,2,128,16},
        {"index_key",0,"bf16",1,2,4,768,2,32,16}}});
    codec::finalize_layout(l); return l;
}
void goldens() {
    auto l=layout();
    check(l.state_layout_sha256=="b7e49a3afbbd54b945ab6757a2d0d466f4e2b6c71152fb8bb6fe8fcd9c451b8f" &&
          l.pools[0].layout_sha256=="e2a0098a53a8f7fb73107f2900023fb2b2cbcd9d2d8bb3a1668e1f744b9e1373","canonical state or pool descriptor changed");
    l.state_fields.clear();
    for(auto role:{"gdn_conv","gdn_recurrent","main_qsa_raw","main_qsa_coordinates","ple_history","sample_hidden",
                   "mtp_conditioning","mtp_qsa_raw","mtp_qsa_coordinates","draft_key","draft_value","draft_key_scale","draft_value_scale"})
        l.state_fields.push_back({role,"bf16",{4,1,1,1},1,16*l.state_fields.size(),16,8,16});
    l.draft_ring.push_back({3,4,1,1,1,"bf16",144,64}); codec::finalize_layout(l);
    check(l.state_layout_sha256=="a786373c322450f68d0daf38aec28bdbd468667b50a015c9098b5db59619fe77","state role or ring descriptor changed");
}
constexpr std::size_t arena=128*1024;
struct Native : codec::RecordTransfer {
    static ContextDirectorySpec spec(unsigned pools) {
        ContextDirectorySpec spec{.ranks={{0,arena,arena}},.state={32,{{0,{{0,256,16}}}}},
            .pools={{0,32,32,8,2,{{0,{1024,16}}}}},.metadata_budget_bytes=16<<20};
        if(pools==2) { auto mtp=spec.pools.front(); mtp.pool_id=1; spec.pools.push_back(mtp); }
        return spec;
    }
    explicit Native(unsigned pools=1) : d(spec(pools)) {}
    ContextDirectory d;
    PrefixStore prefixes{d.metadata_budget()};
    std::array<std::vector<std::byte>,2> banks{std::vector<std::byte>(arena,std::byte{0x91}),std::vector<std::byte>(arena,std::byte{0x72})};
    std::span<std::byte> storage(ContextRecordBinding b) {
        check(b.domain.rank==0 && b.offset>=0 && b.bytes<=arena && size_t(b.offset)<=arena-b.bytes,"binding escaped arena");
        return std::span(banks[static_cast<unsigned>(b.domain.memory)]).subspan(b.offset,b.bytes);
    }
    std::span<std::byte> host_destination(ContextRecordBinding b) override {
        check(b.domain.memory==ContextMemory::Host,"import allocated Device storage"); return storage(b);
    }
    void read(ContextRecordBinding b,std::uint64_t off,std::span<std::byte> dst) override {
        auto src=storage(b).subspan(off,dst.size()); std::copy(src.begin(),src.end(),dst.begin());
    }
};
std::byte marker(unsigned page,unsigned offset) {return std::byte(1+(page*41+offset*7)%251);}
void complete(ContextTransaction& tx) {tx.prepare_actions(); tx.mark_submitted(); tx.mark_completed(); tx.publish();}
struct Source : Native {
    std::vector<ContextSnapshot<DurablePoint>> snapshots;
    std::vector<codec::SourcePoint> points;
    std::vector<unsigned char> initialized=std::vector<unsigned char>(arena);
    void read(ContextRecordBinding b,std::uint64_t off,std::span<std::byte> dst) override {
        const auto mask=std::span(initialized).subspan(b.offset+off,dst.size());
        check(std::all_of(mask.begin(),mask.end(),[](auto v){return v==1;}),"transfer touched a mutable suffix or padding");
        Native::read(b,off,dst);
    }
    explicit Source(unsigned n) {
        auto& h=d.pool(0).histories(); auto demand=h.binding_demand(nullptr,0,n);
        ContextDemand bundle; auto key=bundle.add_history(0,demand); auto grant=d.reserve(bundle);
        auto tx=d.begin_transaction(); tx.add_binding(0,h.prepare_binding(nullptr,0,n,0,grant.reservation->take(key))); complete(tx);
        auto owner=tx.binding(0)->commit();
        auto wr=d.begin_transaction(); h.prepare_write(owner,0,n,wr); complete(wr); h.commit_frontier(owner.handle(),n);
        for(unsigned i=0;i<(n+63)/64;++i) {
            auto binding=h.physical_page(owner.handle(),i,0); auto bytes=storage(binding);
            for (unsigned pos=0;pos<bytes.size();++pos) bytes[pos]=marker(i,pos);
            const auto c=std::min(64U,n-64*i);
            for(unsigned head=0;head<2;++head)
                for(auto [offset,count]:{std::pair{head*64,c},{128+head*64,c},{256+head*128,c*2},
                                        {512+head*128,c*2},{768+head*32,(c/4)*2}})
                    std::fill_n(initialized.begin()+binding.offset+offset,count,1);
        }
        std::vector<int> tokens(n),pos(n); std::vector<std::uint8_t> types(n);
        for(unsigned i=0;i<n;++i) {tokens[i]=19+i; pos[i]=i/2; types[i]=(i==1||i==2);}
        models::frontend::VisionItem item{.modality=models::frontend::Modality::Video,.grid={1,1,1},.patch_count=1,
            .timestamps={-0.0,1.25},.token_spans={{1,2}}}; item.content_digest[0]=0xfe;
        std::array<std::uint8_t,32> prep{0x95}; MediaIdentityView media{&item,&prep};
        InputIdentityView view{TokenView(tokens),types,{pos,std::span<const int>{},tokens},-2,n>=3?std::span(&media,1):std::span<MediaIdentityView>{}};
        auto capture=[&](unsigned f,DurablePointRole role) {
            auto state=*d.states().reserve_destination(); d.states().complete_initialization(state); d.states().freeze(state);
            auto bind=d.states().device_binding(state); auto bytes=storage(bind);
            std::fill(bytes.begin(),bytes.end(),std::byte(0xa0+snapshots.size()));
            std::fill_n(initialized.begin()+bind.offset+16,8,1);
            DurablePoint m{.role=role,.origin=role==DurablePointRole::Continuation?DurablePointOrigin::Semantic:DurablePointOrigin::Intermediate,
                           .main_frontier=f,.rope_delta=-2,.ple_raw_tail=std::array<int,2>{f==1 ? 2:tokens[f-2],tokens[f-1]}};
            std::vector<HistoryPrefix> hp; hp.push_back(h.retain_prefix(owner.handle(),f));
            snapshots.emplace_back(d.states(),Continuation<DurablePoint>{state,std::move(m)},std::move(hp),prefixes.prepare(42,view,f));
        };
        if(n>1) capture(1,DurablePointRole::InputReplay);
        capture(n,DurablePointRole::Continuation);
        for(const auto& snap:snapshots) points.push_back({snap.continuation().metadata,snap.continuation().image,
            snap.input_prefix().id(),snap.prefixes(),{{16,8}}});
    }
};

struct Root {
    std::filesystem::path path;
    Root(){char temp[]="/tmp/ninfer-durable-XXXXXX"; auto p=mkdtemp(temp); check(p,"mkdtemp"); path=p;}
    ~Root(){std::error_code ec; std::filesystem::remove_all(path,ec);}
};
// Real files. Refuse non-contiguous writes, oversized calls, unfinished files, rereads or a second pass.
struct Files : ContinuationCheckpointWriter {
    Root root;
    std::map<std::string,DurablePayload,std::less<>> descriptors;
    std::map<std::string,std::ofstream,std::less<>> files;
    bool write_file(std::string_view path,std::uint64_t pos,std::uint64_t total,std::span<const std::byte> bytes,std::uint32_t a) override {
        check(bytes.size()<=23,"unbounded write"); std::string key(path);
        if (!descriptors.contains(key)) {
            descriptors.emplace(key,DurablePayload{key,total,"",a}); auto name=root.path/key;
            std::filesystem::create_directories(name.parent_path()); files.try_emplace(key,name,std::ios::binary);
        }
        auto& f=files.at(key); check(f.tellp()==std::streampos(pos) && pos+bytes.size()<=total,"noncontiguous file");
        f.write(reinterpret_cast<const char*>(bytes.data()),bytes.size()); return bool(f);
    }
    bool finish() override {
        for(auto& [name,d]:descriptors) {
            auto& f=files.at(name); check(f.tellp()==std::streampos(d.bytes),"partial write"); f.close();
            std::ifstream in(root.path/name,std::ios::binary); crypto::Sha256 sha;
            std::array<char,256> buf; while(in.read(buf.data(),buf.size()) || in.gcount()) sha.update(std::as_bytes(std::span(buf).first(in.gcount())));
            d.sha256=crypto::sha256_hex(sha.finish());
        }return true;
    }
    void replace_index(const DurableCheckpointSet& set) {
        auto bytes=codec::encode(set);
        std::ofstream out(root.path/"engine/index.cbor",std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
        check(bool(out),"could not replace fixture index");
        descriptors.at("engine/index.cbor")={"engine/index.cbor",bytes.size(),crypto::sha256_hex(crypto::sha256(std::as_bytes(std::span(bytes)))),1};
    }
};
struct Reader : ContinuationCheckpointReader {
    explicit Reader(const Files& f):f(f){} const Files& f;
    mutable std::map<std::string,std::ifstream,std::less<>> open;
    mutable std::map<std::string,crypto::Sha256,std::less<>> delivered;
    mutable DurableReason failure=DurableReason::IoUnavailable;
    std::optional<std::uint64_t> file_size(std::string_view s) const override {auto d=file_descriptor(s); return d ? std::optional(d->bytes) : std::nullopt;}
    std::optional<DurablePayload> file_descriptor(std::string_view s) const override {
        auto it=f.descriptors.find(s); return it==f.descriptors.end()?std::nullopt:std::optional(it->second);
    }
    bool read_file(std::string_view s,std::uint64_t off,std::span<std::byte> dst) const override {
        auto key=std::string(s);auto [it,added]=open.try_emplace(key,f.root.path/key,std::ios::binary);
        check(dst.size()<=23 && it->second.tellg()==std::streampos(off),"unbounded or repeated read");
        if (!it->second.read(reinterpret_cast<char*>(dst.data()),dst.size())) return false;
        delivered[key].update(dst);
        return true;
    }
    bool verify_complete() const override {
        for (auto& [name,d]:f.descriptors) {
            if(!open.contains(name) || open.at(name).tellg()!=std::streampos(d.bytes)) {
                failure=DurableReason::PayloadSizeMismatch;
                return false;
            }
            if(crypto::sha256_hex(delivered.at(name).finish())!=d.sha256) {
                failure=DurableReason::PayloadDigestMismatch;
                return false;
            }
        }
        return true;
    }
    DurableReason failure_reason() const noexcept override {return failure;}
    std::shared_ptr<const ContinuationCheckpointReader> fresh_reader() const override {return std::make_shared<Reader>(f);}
};
codec::StateRuns visibility(const DurableCheckpointSet& s) {return codec::StateRuns(s.states.size(),{{16,8}});}
void empty(Native& v) {
    check(!v.d.states().occupied() && !v.d.pool(0).histories().occupied() && !v.d.pool(0).pages().occupied() &&
          !v.prefixes.usage().stored_tokens && !v.d.records().pool({0,ContextMemory::Host}).usage().reserved_bytes,"aborted import leaked records");
}
void malformed(const DurableCheckpointSet& set, const DurableNativeLayout& layout) {
    using json=nlohmann::json;
    auto bytes=codec::encode(set);
    auto original=json::from_cbor(bytes);
    auto bad_doc=[&](auto change) {
        auto doc=original; change(doc);
        auto bad=json::to_cbor(doc);
        rejects([&]{(void)codec::decode(std::as_bytes(std::span(bad)),{});});
    };
    bad_doc([](auto& d){d["unknown"]=true;});
    bad_doc([](auto& d){d.erase("points");});
    bad_doc([](auto& d){d["identities"][0].erase("execution_frontiers");});
    bad_doc([](auto& d){d["points"][0]["origin"]="future";});
    bad_doc([](auto& d){d["points"][0]["rope_delta"]=UINT64_MAX;});
    bad_doc([](auto& d){d["points"][0]["main_frontier"]=1.25;});
    bad_doc([](auto& d){d["states"][0]["offset"]=UINT64_MAX;});
    bad_doc([](auto& d){d["payloads"][0]["path"]="engine/kv/00.bin";});
    bad_doc([](auto& d){d["pools"][0]["pages"][1]["offset"]=0;});
    bad_doc([](auto& d){d["histories"][0]["pages"][1]=0;});
    bad_doc([](auto& d){d["pools"][0]["pages"][1]["committed_tokens"]=2;});
    bad_doc([](auto& d){d["endpoint"]=0;});
    bad_doc([](auto& d){d["points"][0]["role"]="continuation";});
    bad_doc([](auto& d){d["payloads"][0]["alignment"]=0;});
    bad_doc([](auto& d){d["states"].push_back(d["states"][0]);});
    auto truncated=std::as_bytes(std::span(bytes)).first(bytes.size()-1);
    rejects([&]{(void)codec::decode(truncated,{});});
    std::array<unsigned char,9> huge_map{0xbb,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff};
    rejects([&]{(void)codec::decode(std::as_bytes(std::span(huge_map)),{});});
    rejects([&]{(void)codec::decode(std::as_bytes(std::span(bytes)),{.manifest_bytes=bytes.size()-1});},DurableReason::MetadataLimit);
    auto bad_identity=[&](auto change) {
        auto copy=set; change(copy.identities.back());
        rejects([&]{codec::validate_identities(copy,42);});
    };
    bad_identity([](auto& id){id.execution_frontiers={1};});
    bad_identity([](auto& id){id.positions[1].pop_back();});
    bad_identity([](auto& id){id.shortlist_tag[0]^=1;});
    bad_identity([](auto& id){id.vision_items[0].preparation_sha256.reset();});
    bad_identity([](auto& id){id.vision_items[0].timestamps_bits[0]="7ff0000000000000";});
    bad_identity([](auto& id){id.vision_items[0].token_spans[0]={64,2};});
    auto other=layout;
    other.pools[0].planes.back().tokens_per_row=1;
    Native fresh;
    rejects([&]{(void)codec::prepare_import(fresh.d,fresh.prefixes,42,set,other,visibility(set),{});},DurableReason::FingerprintMismatch);
    empty(fresh);
}

void run(unsigned n,bool failure_sweep) {
    Source src(n); const auto l=layout(); Files files;
    DurableLimits limits{.staging_bytes=23};
    std::array<std::byte,23> staging;
    if (failure_sweep) {
        bool done=false;
        for (std::ptrdiff_t fault=0;!done;++fault) {
            try {
                fail_at=fault;
                auto plan=codec::prepare_export(src.d,src.prefixes,l,src.points,ContextMemory::Device,limits);
                fail_at=-1; done=true;
            } catch (const std::bad_alloc&) { fail_at=-1; }
            for (const auto& point:src.points)
                check(!src.d.states().source_pins(point.state),"failed export retained image pin");
            const auto h=src.snapshots.back().prefix(0).history();
            for (unsigned i=0;i<(n+63)/64;++i) {
                auto& pool=src.d.pool(0);
                check(!pool.pages().source_pins(pool.histories().logical_page(h,i)),"failed export retained page pin");
            }
        }
    }
    auto export_plan=codec::prepare_export(src.d,src.prefixes,l,src.points,ContextMemory::Device,limits);
    src.snapshots.clear(); // Physical bytes survive loss of the last named checkpoint.
    if(n==4) {
        struct Refusal : Files {
            unsigned writes=0,drains=0;
            bool write_file(std::string_view name,std::uint64_t pos,std::uint64_t total,
                            std::span<const std::byte> bytes,std::uint32_t align) override {
                if (++writes==2) return false;
                return Files::write_file(name,pos,total,bytes,align);
            }
            bool finish() override { ++drains; throw std::runtime_error("partial file close failed"); }
        } refusal;
        rejects([&]{(void)export_plan.write(src,refusal,staging);},DurableReason::IoUnavailable);
        check(refusal.drains==1,"failed producer dropped accepted writes without drain");
    }
    auto stats=export_plan.write(src,files,staging);
    check(stats.restored_tokens==n && stats.pages==(n+63)/64 && stats.points==src.points.size(),"incorrect export counts");
    const auto& set=export_plan.set();
    const auto& index_hash = files.descriptors.at("engine/index.cbor").sha256;
    if (n==1) check(index_hash=="89b629cf8c9bbe7776acf0c1b643cea0b3f06b0fde7d214e02d472b5788fb072","single-point CBOR golden");
    if (n==65) check(index_hash=="73a4ff3af507858d6a39412bb257a2c578251daa4bed5a1914a0e9d9b2a6be99","media and shared-page CBOR golden");
    check(set.histories.size()==1 && set.pools[0].pages.size()==stats.pages,"shared history or page serialized twice");
    Reader reader(files);
    auto index=codec::read_index(reader,limits); codec::validate(index,l,limits); codec::validate_identities(index,42);
    codec::validate_payloads(index,reader,l,visibility(index),staging);
    if(n==65) malformed(index,l);
    Native dest;
    if(n==4) {
        struct Transient : Reader {
            using Reader::Reader;
            bool read_file(std::string_view path,std::uint64_t off,std::span<std::byte> dst) const override {
                return path=="engine/index.cbor" && Reader::read_file(path,off,dst);
            }
        } io(files);
        auto s=codec::read_index(io,limits);
        rejects([&]{codec::validate_payloads(s,io,l,visibility(s),staging);},DurableReason::IoUnavailable);
    }
    {
        Reader pass(files); auto fresh=codec::read_index(pass,limits);
        auto plan=codec::prepare_import(dest.d,dest.prefixes,42,fresh,l,visibility(fresh),limits);
        rejects([&]{(void)plan.finish();});
        plan.fill(pass,dest,staging);
        auto restored=plan.finish();
        // Independent cell oracle: two heads per plane, compressed index only after a block of four.
        std::vector<codec::SourcePoint> again;
        for(std::size_t i=0;i<restored.size();++i) {
            auto& pt=restored[i]; auto f=index.points[i].main_frontier;
            check(dest.prefixes.key(pt.identity.id()).digests==set.identities[set.points[i].identity].shortlist_tag &&
                  pt.histories[0].frontier()==f && dest.d.states().residency(pt.image)==StateResidency::HostOnly,
                  "restored point lost native ownership or exact frontier");
            auto state_bytes=dest.storage(dest.d.states().host_binding(pt.image));
            for(unsigned j=0;j<state_bytes.size();++j) check(state_bytes[j]==(j>=16&&j<24?std::byte(0xa0+i):std::byte{}),"state padding or initialized cells differ");
            again.push_back({index.points[i],pt.image,pt.identity.id(),pt.histories,{{16,8}}});
            if(f!=n) continue;
            for(unsigned p=0;p<(f+63)/64;++p) {
                auto& pool=dest.d.pool(0);auto page=pool.histories().logical_page(pt.histories[0].history(),p);
                auto columns=std::min(64U,n-p*64);
                check(!pool.pages().device_resident(page) && pool.pages().host_coverage(page,0)==columns &&
                      !pool.histories().active(pt.histories[0].history()),"restored KV has excess coverage, row or Device ownership");
                auto data=dest.storage(pool.pages().host_binding(page,0)); std::array<std::byte,1024> expect{};
                for(unsigned head=0;head<2;++head) {
                    auto plane=[&](unsigned begin,unsigned stride,unsigned live){
                        for(unsigned j=0;j<live;++j) {auto off=begin+head*stride+j; expect[off]=marker(p,off);}
                    };
                    plane(0,64,columns); plane(128,64,columns); plane(256,128,2*columns); plane(512,128,2*columns);
                    plane(768,32,2*(columns/4));
                }
                check(std::equal(expect.begin(),expect.end(),data.begin()),"page exposed stale suffix, scale, partial index or padding");
            }
        }
        auto host=codec::prepare_export(dest.d,dest.prefixes,l,again,ContextMemory::Host,limits);
        Files second; host.write(dest,second,staging);
        check(files.descriptors==second.descriptors,"Host restart changed file content, identity or descriptor");
    }
    empty(dest);
    if(n==1) {
        // The first token has no MTP KV yet; its pool and its exactly empty authenticated
        // file must still survive import and re-export.
        auto active=l;
        auto mtp=l.pools.front(); mtp.pool_id=1; mtp.name="mtp";
        active.pools.push_back(mtp); codec::finalize_layout(active);
        auto s=index; s.pools.push_back({active.pools[1],{}});
        s.histories.push_back({1,{},0}); s.points[0].histories.push_back({1,0});
        s.points[0].mtp_frontier=0;
        DurablePayload empty_pool{"engine/kv/1.bin",0,crypto::sha256_hex(crypto::sha256({})),16};
        s.payloads.insert(s.payloads.begin()+1,empty_pool); ++s.states[0].payload;
        files.descriptors.emplace(empty_pool.path,empty_pool);
        std::ofstream(files.root.path/empty_pool.path,std::ios::binary).close(); files.replace_index(s);
        Reader pass(files); auto actual=codec::read_index(pass,limits);
        Native target(2); auto plan=codec::prepare_import(target.d,target.prefixes,42,actual,active,visibility(actual),limits);
        plan.fill(pass,target,staging); auto points=plan.finish();
        auto& point=points.front(); check(point.histories[1].frontier()==0 && !target.d.pool(1).pages().occupied(),"invented MTP coverage");
        codec::SourcePoint endpoint{actual.points[0],point.image,point.identity.id(),point.histories,{{16,8}}};
        Files after;
        auto saved=codec::prepare_export(target.d,target.prefixes,active,std::span(&endpoint,1),ContextMemory::Host,limits);
        saved.write(target,after,staging);
        check(files.descriptors==after.descriptors,"zero-coverage MTP changed on restart");
    }
    if(!failure_sweep) return;
    // Construct fresh tables on every attempt: caching allocator slabs cannot hide a failing prepare step.
    bool completed=false;
    for(std::ptrdiff_t fail=0;!completed;++fail) {
        check(fail<10000,"allocation sweep did not converge");
        Native target;
        try {
            fail_at=fail;
            auto plan=codec::prepare_import(target.d,target.prefixes,42,index,l,visibility(index),limits);
            fail_at=-1; completed=true;
        } catch(const std::bad_alloc&) {fail_at=-1;}
        empty(target);
        check(target.d.states().available_descriptors()==target.d.states().capacity() &&
              target.d.pool(0).pages().available_descriptors()==target.d.pool(0).pages().capacity(),"unreturned descriptor reservation");
    }
    // Independent histories over one shared page and StateImage, with an unpublished import.
    {
        Native target;
        auto fork=index;
        fork.histories.push_back({0,{0},1});
        fork.points[0].histories[0].history=1;
        auto alias=fork.points[0];
        alias.role=DurablePointRole::LongAnchor;
        fork.points.push_back(alias);
        {
            Reader other(files); (void)codec::read_index(other,limits);
            auto mismatch=codec::prepare_import(target.d,target.prefixes,42,fork,l,visibility(fork),limits);
            rejects([&]{mismatch.fill(other,target,staging);});
        }
        files.replace_index(fork);
        Reader pass(files); auto exact=codec::read_index(pass,limits);
        auto plan=codec::prepare_import(target.d,target.prefixes,42,exact,l,visibility(exact),limits);
        plan.fill(pass,target,staging);
        fail_at=0;
        auto adopted=plan.finish(); // No allocation between verified bytes and native adoption.
        fail_at=-1;
        auto short_h=adopted[0].histories[0].history();
        auto long_h=adopted[1].histories[0].history();
        auto& hd=target.d.pool(0).histories();
        check(short_h!=long_h && hd.logical_page(short_h,0)==hd.logical_page(long_h,0) &&
              adopted[0].image==adopted.back().image && target.d.states().checkpoint_references(adopted[0].image)==2,
              "import duplicated a shared page or state");
        adopted.clear();
        empty(target);
        files.replace_index(index);
    }
    // Changed delivered bytes despite original authenticated descriptor: never publish a partial point.
    auto desc=files.descriptors.at("engine/state/0.bin");
    std::fstream f(files.root.path/desc.path,std::ios::in|std::ios::out|std::ios::binary);
    f.seekp(16); f.put('\0'); f.close();
    {
        Reader bad(files); auto s=codec::read_index(bad,limits); auto plan=codec::prepare_import(dest.d,dest.prefixes,42,s,l,visibility(s),limits);
        rejects([&]{plan.fill(bad,dest,staging);},DurableReason::PayloadDigestMismatch);
        rejects([&]{(void)plan.finish();});
    }
    empty(dest);
}
} // namespace

int main() {
    try {
        goldens();
        for(auto c:{1U,3U,4U,63U,64U,65U,321U}) run(c,c==65);
        std::cout<<"OK: canonical descriptors, frozen exports, Host restore and prepare rollback\n";
    } catch(const std::exception& e) {
        std::cerr<<"FAIL: "<<e.what()<<'\n'; return 1;
    }
}
