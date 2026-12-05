#include "models/common/context/durable_stream.h"

#include <utility>

namespace ninfer::models::context::durable {
using namespace runtime;
ImportedPoint::ImportedPoint(ImportedPoint&& other) noexcept
    : image(other.image), histories(std::move(other.histories)), identity(std::move(other.identity)),
      owner_(std::exchange(other.owner_,nullptr)) {}
ImportedPoint::~ImportedPoint() {
    if (owner_ && !owner_->release_checkpoint_owner(image)) std::terminate();
}
struct ImportPlan::Impl {
    Impl(ContextDirectory& d,DurableCheckpointSet value,const DurableNativeLayout& layout,StateRuns runs,std::uint64_t window)
        : directory(d), addresses(d.pin_addresses()), set(std::move(value)), streams(set,layout,std::move(runs)), limit(window) {}
    ~Impl() {
        for(std::size_t i=0;i<pages.size();++i)
            for(auto page:pages[i]) if(!directory.pool(i).pages().release_reference(page)) std::terminate();
    }
    ContextDirectory& directory;
    ContextDirectory::AddressPin addresses;
    DurableCheckpointSet set;
    Streams streams;
    std::uint64_t limit;
    std::vector<StateDirectory::Destination> states;
    std::vector<std::vector<PageId>> pages;
    std::vector<ImportedPoint> points;
    Bindings bindings;
    bool started=false, filled=false;
};
ImportPlan::ImportPlan(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ImportPlan::ImportPlan(ImportPlan&&) noexcept = default;
ImportPlan::~ImportPlan() = default;

ImportPlan prepare_import(ContextDirectory& d,PrefixStore& store,std::uint32_t domain,
                          DurableCheckpointSet set,const DurableNativeLayout& layout,
                          StateRuns runs,const DurableLimits& limits) {
    validate(set,layout,limits);
    require(limits.staging_bytes,"empty read window",DurableReason::StagingLimit);
    require(!d.maintenance_pending(),"directory addresses busy",DurableReason::TransactionBusy);
    require(d.pool_count()==set.pools.size() && d.records().ranks().size()==1 && d.records().ranks()[0].rank==0 &&
            d.states().image_bytes()==layout.state_bytes,"directory geometry differs",DurableReason::FingerprintMismatch);
    for(std::size_t i=0;i<set.pools.size();++i) {
        const auto& parts=d.pool(i).pages().layout().parts;
        require(parts.size()==1 && parts.front().rank==0 && parts.front().record.bytes==layout.pools[i].page_bytes,
                "directory page geometry differs",DurableReason::FingerprintMismatch);
    }
    validate_identities(set,domain);
    try {
        auto plan=std::make_unique<ImportPlan::Impl>(d,std::move(set),layout,std::move(runs),limits.staging_bytes);
        const auto& s=plan->set;
        std::vector<PrefixRef> identities;
        identities.reserve(s.identities.size());
        for(const auto& id:s.identities) identities.push_back(rebuild_identity(store,domain,id));
        ContextDemand demand;
        std::vector<ContextDemandId> states,pages,histories;
        for(std::size_t i=0;i<s.states.size();++i)
            states.push_back(demand.add_state({.count=1,.logical_count=1,.memory=ContextMemory::Host}));
        for(const auto& pool:s.pools) {
            auto count=static_cast<std::uint32_t>(pool.pages.size());
            pages.push_back(count ? demand.add_history(pool.layout.pool_id,count,ContextMemory::Host,{0},count) : ContextDemandId{});
        }
        for(const auto& h:s.histories) {
            HistoryMetadataDemand metadata{.growth_pages=static_cast<std::uint32_t>(h.pages.size())};
            histories.push_back(demand.add_history({h.pool,{},0,metadata}));
        }
        auto reserved=d.try_reserve_optional(demand);
        require(reserved.has_value(),"no immediate Host placement",DurableReason::Capacity);
        for(auto id:states) plan->states.push_back(d.states().reserve_host_initialization(reserved->take(id)));
        plan->pages.resize(s.pools.size());
        for(std::size_t i=0;i<pages.size();++i) {
            if(!pages[i].valid()) continue;
            auto claim=reserved->take(pages[i]); auto& ids=plan->pages[i];
            ids.reserve(s.pools[i].pages.size());
            for(const auto& p:s.pools[i].pages)
                ids.push_back(d.pool(i).pages().reserve_host_initialization(claim,p.committed_tokens));
        }
        std::vector<HistoryOwner> owners;
        for(std::size_t i=0;i<s.histories.size();++i) {
            const auto& h=s.histories[i]; std::vector<PageId> refs; refs.reserve(h.pages.size());
            for(auto id:h.pages) refs.push_back(plan->pages[h.pool].at(id));
            owners.push_back(d.pool(h.pool).histories().prepare_host_history(reserved->take(histories[i]),refs,h.committed_tokens));
        }
        plan->points.reserve(s.points.size());
        for(const auto& p:s.points) {
            auto& point=plan->points.emplace_back(); point.image=plan->states[p.state].image(); point.identity=identities[p.identity];
            for(const auto& h:p.histories) {
                auto handle=owners[h.history].handle();
                point.histories.push_back(d.pool(handle.pool_id).histories().retain_prefix(handle,h.frontier));
            }
        }
        for(const auto& file:plan->streams.files) {
            auto& binds=plan->bindings.emplace_back(); binds.reserve(file.size());
            for(const auto& r:file) binds.push_back(r.pool==UINT32_MAX ? d.states().host_binding(plan->states[r.index].image()) :
                d.pool(r.pool).pages().host_binding(plan->pages[r.pool][r.index],0));
        }
        return ImportPlan(std::move(plan));
    } catch(const MetadataExhausted&) { throw Error(DurableReason::Capacity,"native import metadata exhausted"); }
}
void ImportPlan::fill(const ContinuationCheckpointReader& reader,RecordTransfer& transfer,std::span<std::byte> staging,
                      std::stop_token stop) {
    auto& p=*impl_; require(!p.started,"import fill is single pass"); p.started=true;
    read_payloads(p.set,p.streams,reader,staging.first(std::min<std::uint64_t>(staging.size(),p.limit)),&transfer,&p.bindings,stop);
    p.filled=true;
}
std::vector<ImportedPoint> ImportPlan::finish() {
    require(impl_ && impl_->filled,"native import not verified");
    auto& p=*impl_; auto& states=p.directory.states();
    for(auto& st:p.states) states.complete_host_initialization(st.image());
    for(std::size_t i=0;i<p.pages.size();++i)
        for(auto id:p.pages[i]) p.directory.pool(i).pages().complete_host_initialization(id);
    for(auto& point:p.points) { states.retain_checkpoint_reference(point.image); point.owner_=&states; }
    for(auto& st:p.states) (void)st.release();
    auto out=std::move(p.points); impl_.reset(); return out;
}
} // namespace ninfer::models::context::durable
