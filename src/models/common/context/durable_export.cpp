#include "models/common/context/durable_stream.h"

#include <map>
#include <tuple>

namespace ninfer::models::context::durable {
using namespace runtime;
struct ExportPlan::Impl {
    explicit Impl(ContextDirectory& d) : addresses(d.pin_addresses()) {}
    ContextDirectory::AddressPin addresses;
    std::vector<HistoryPrefix> prefixes;
    std::vector<StateDirectory::ReadLease> state_pins;
    std::vector<PageDirectory::ReadLease> page_pins;
    DurableCheckpointSet set;
    Bindings bindings;
    std::optional<Streams> streams;
    DurableLimits limits;
    DurableCheckpointStats stats;
};
ExportPlan::ExportPlan(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ExportPlan::ExportPlan(ExportPlan&&) noexcept = default;
ExportPlan::~ExportPlan() = default;
const DurableCheckpointSet& ExportPlan::set() const { return impl_->set; }

ExportPlan prepare_export(ContextDirectory& d,const PrefixStore& prefixes,const DurableNativeLayout& layout,
                          std::span<const SourcePoint> sources,ContextMemory preferred,const DurableLimits& limits) {
    require(limits.staging_bytes,"empty write window",DurableReason::StagingLimit);
    require(limits.write_buffer_bytes,"empty writer queue",DurableReason::StagingLimit);
    require(!sources.empty() && sources.size()<=std::min(kDurableMaxPoints,limits.max_points),"native point limit",DurableReason::MetadataLimit);
    require(layout.pools.size()==d.pool_count() && d.records().ranks().size()==1 &&
            d.records().ranks().front().rank==0 && d.states().image_bytes()==layout.state_bytes,"incompatible directory",DurableReason::FingerprintMismatch);
    require(!d.maintenance_active(),"native addresses busy",DurableReason::TransactionBusy);
    auto impl=std::make_unique<ExportPlan::Impl>(d);
    impl->limits=limits;
    auto& set=impl->set;
    set.architecture="qwen4"; set.native_codec=layout.continuation_codec; set.state_layout_sha256=layout.state_layout_sha256;
    for(const auto& l:layout.pools) set.pools.push_back({l,{}});
    std::vector<PrefixId> identities;
    std::vector<StateId> states;
    std::vector<HistoryId> histories;
    StateRuns runs;
    // Equality here means the same live directory object, never just a digest or byte address.
    auto intern=[](auto& vec,auto h){
        auto it=std::find(vec.begin(),vec.end(),h); auto id=std::uint32_t(it-vec.begin());
        if(it==vec.end()) vec.push_back(h);
        return id;
    };
    std::uint64_t identity_budget=metadata_limit(limits);
    const auto domain=prefixes.domain(sources.front().identity);
    for(const auto& src:sources) {
        auto p=src.metadata;
        require(p.main_frontier && prefixes.domain(src.identity)==domain && prefixes.frontier(src.identity)==p.main_frontier && src.histories.size()==d.pool_count(),"incomplete point inventory");
        p.identity=intern(identities,src.identity);
        if(p.identity==set.identities.size()) {
            set.identities.push_back(capture_identity(prefixes,src.identity,identity_budget));
        }
        p.state=intern(states,src.state);
        if(p.state==runs.size()) runs.push_back(src.state_runs);
        else require(runs[p.state]==src.state_runs,"shared state has different visibility");
        p.histories.clear();
        for(std::size_t i=0;i<src.histories.size();++i) {
            const auto& h=src.histories[i]; require(h.valid() && h.history().pool_id==i,"invalid retained history");
            auto id=intern(histories,h.history());
            if(id==set.histories.size()) set.histories.push_back({std::uint32_t(i),{},0});
            auto& table=set.histories[id]; table.committed_tokens=std::max(table.committed_tokens,h.frontier());
            p.histories.push_back({id,h.frontier()}); impl->prefixes.push_back(h);
        }
        if(p.role==DurablePointRole::Continuation) set.endpoint=set.points.size();
        set.points.push_back(std::move(p));
    }
    std::vector<std::vector<PageId>> pages(d.pool_count());
    require(states.size()+pages.size()<std::min(limits.max_files,kDurableMaxFiles),"native file limit",DurableReason::MetadataLimit);
    std::vector<std::map<std::pair<std::uint32_t,std::uint32_t>,std::uint32_t>> page_index(d.pool_count());
    for(std::size_t h=0;h<histories.size();++h) {
        auto& table=set.histories[h]; auto pool=table.pool;
        auto remaining=table.committed_tokens; const auto& hd=d.pool(pool).histories();
        require(remaining<=hd.committed_frontier(histories[h]),"history frontier uncommitted");
        for(unsigned i=0;remaining;++i) {
            const auto handle=hd.logical_page(histories[h],i);
            auto [it,fresh]=page_index[pool].try_emplace(std::pair{handle.index,handle.generation},pages[pool].size());
            if(fresh) { pages[pool].push_back(handle); set.pools[pool].pages.emplace_back(); }
            auto id=it->second; table.pages.push_back(id);
            auto n=std::min<std::uint32_t>(remaining,kPagedKVPageSize); remaining-=n;
            auto& columns=set.pools[pool].pages[id].committed_tokens; columns=std::max(columns,n);
        }
    }
    // Allocate path-sorted dense payload IDs before freezing record bindings.
    const std::string empty_hash(64,'0');
    for (std::size_t i=0;i<states.size();++i)
        set.payloads.push_back({"engine/state/"+std::to_string(i)+".bin",layout.state_bytes,empty_hash,layout.state_alignment});
    for (std::size_t i=0;i<pages.size();++i) {
        const auto& l=layout.pools[i]; require(l.page_bytes && pages[i].size()<=UINT64_MAX/l.page_bytes,"pool size overflow");
        set.payloads.push_back({"engine/kv/"+std::to_string(i)+".bin",pages[i].size()*l.page_bytes,empty_hash,l.alignment});
    }
    std::sort(set.payloads.begin(),set.payloads.end(),[](const auto& a,const auto& b){return a.path<b.path;});
    impl->bindings.resize(set.payloads.size());
    auto payload=[&](std::string path){return std::uint32_t(std::lower_bound(set.payloads.begin(),set.payloads.end(),path,
            [](const auto& p,const auto& k){return p.path<k;})-set.payloads.begin());};
    for(std::size_t i=0;i<states.size();++i) {
        auto h=states[i]; auto& sd=d.states(); const bool host=sd.host_resident(h);
        require(sd.role(h)==StateRole::CheckpointImmutable && sd.content_epoch(h) && sd.variant(h)==0,"state is not a committed checkpoint");
        require(host || (preferred==ContextMemory::Device && sd.device_resident(h)),"no covered state replica for route",DurableReason::Capacity);
        auto mem=host ? ContextMemory::Host : ContextMemory::Device;
        impl->state_pins.push_back(sd.read(h,mem));
        auto bind=host ? sd.host_binding(h) : sd.device_binding(h);
        require(bind.bytes==layout.state_bytes,"leased state extent differs");
        auto id=payload("engine/state/"+std::to_string(i)+".bin"); impl->bindings[id].push_back(bind);
        set.states.push_back({set.state_layout_sha256,id,0,bind.bytes});
    }
    for(std::size_t i=0;i<pages.size();++i) {
        auto id=payload("engine/kv/"+std::to_string(i)+".bin"); auto& pd=d.pool(i).pages();
        for(std::size_t j=0;j<pages[i].size();++j) {
            auto h=pages[i][j]; auto& p=set.pools[i].pages[j]; const auto n=p.committed_tokens;
            const bool host=pd.host_covers(h,0,n);
            require(host || (preferred==ContextMemory::Device && pd.device_covers(h,0,n)),"no covered page replica for route",DurableReason::Capacity);
            impl->page_pins.push_back(host ? pd.read_host(h,0,n) : pd.read_device_prefix(h,0,n));
            const auto bind=impl->page_pins.back().binding(); require(bind.bytes==layout.pools[i].page_bytes,"leased page extent differs");
            impl->bindings[id].push_back(bind); p.payload=id; p.offset=j*bind.bytes; p.bytes=bind.bytes;
        }
    }
    validate(set,layout,limits); validate_identities(set,domain);
    auto& stats=impl->stats;
    stats.frontier_tokens=stats.restored_tokens=set.points[set.endpoint].main_frontier;
    stats.states=states.size(); stats.points=sources.size(); stats.pages=impl->page_pins.size();
    for(const auto& p:set.payloads) stats.payload_bytes+=p.bytes;
    impl->streams.emplace(set,layout,std::move(runs));
    return ExportPlan(std::move(impl));
}
DurableCheckpointStats ExportPlan::write(RecordTransfer& transfer,ContinuationCheckpointWriter& writer,std::span<std::byte> staging) {
    auto& p=*impl_; auto stats=p.stats;
    auto window=staging.first(std::min({p.limits.staging_bytes,p.limits.write_buffer_bytes,std::uint64_t(staging.size())}));
    // Hash fields are fixed width; bound even a refused set before emitting any payload.
    auto index=encode(p.set);
    require(index.size()<=metadata_limit(p.limits) && index.size()<=UINT64_MAX-stats.payload_bytes,"native index exceeds limit",DurableReason::MetadataLimit);
    auto offsets=payload_hash_offsets(index,p.limits);
    require(offsets.size()==p.set.payloads.size(),"native descriptor count differs");
    try {
        write_payloads(p.set,*p.streams,writer,window,transfer,p.bindings);
        for (std::size_t i=0;i<offsets.size();++i) {
            const auto& hash = p.set.payloads[i].sha256;
            std::copy(hash.begin(),hash.end(),index.begin()+offsets[i]);
        }
        auto bytes=std::as_bytes(std::span(index));
        for(std::size_t pos=0;pos<bytes.size();) {
            auto part=bytes.subspan(pos,std::min(window.size(),bytes.size()-pos));
            require(writer.write_file("engine/index.cbor",pos,bytes.size(),part,1),"index write failed",DurableReason::IoUnavailable);
            pos+=part.size();
        }
    } catch (...) {
        // Accepted chunks are owned by the writer. Retire them off-worker even on a later
        // transfer error; failure to close a partial file must not replace the first cause.
        try { (void)writer.finish(); } catch (...) {}
        throw;
    }
    require(writer.finish(),"native writes did not retire",DurableReason::IoUnavailable);
    stats.payload_bytes+=index.size(); return stats;
}
} // namespace ninfer::models::context::durable
