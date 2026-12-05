#include "models/common/context/durable_internal.h"
#include "models/common/context/durable_layout.h"
#include "core/sha256.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

// These field lists are the K1 wire inventory, not native object-memory serialization.
namespace ninfer::runtime {
NLOHMANN_JSON_SERIALIZE_ENUM(DurablePointRole, {
    {DurablePointRole::Continuation, "continuation"},
    {DurablePointRole::InputReplay, "input_replay"},
    {DurablePointRole::LongAnchor, "long_anchor"}})
NLOHMANN_JSON_SERIALIZE_ENUM(DurablePointOrigin, {
    {DurablePointOrigin::Semantic, "semantic"},
    {DurablePointOrigin::Intermediate, "intermediate"}})
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurablePayload, path, bytes, sha256, alignment)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurableTokenSpan, begin, count)
void to_json(nlohmann::json& j, const DurableVisionIdentity& v) {
    j = {{"modality",v.modality},{"temporal",v.temporal},{"height",v.height},{"width",v.width},
         {"patch_begin",v.patch_begin},{"patch_count",v.patch_count},{"content_sha256",v.content_sha256},
         {"timestamps_bits",v.timestamps_bits},{"token_spans",v.token_spans}};
    if (v.preparation_sha256) j["preparation_sha256"] = *v.preparation_sha256;
}
void from_json(const nlohmann::json& j, DurableVisionIdentity& v) {
    j.at("modality").get_to(v.modality); j.at("temporal").get_to(v.temporal);
    j.at("height").get_to(v.height); j.at("width").get_to(v.width);
    j.at("patch_begin").get_to(v.patch_begin); j.at("patch_count").get_to(v.patch_count);
    j.at("content_sha256").get_to(v.content_sha256); j.at("timestamps_bits").get_to(v.timestamps_bits);
    j.at("token_spans").get_to(v.token_spans);
    if (j.contains("preparation_sha256")) v.preparation_sha256 = j.at("preparation_sha256").get<std::string>();
}
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurableIdentity, ledger, token_types, positions,
    execution_frontiers, vision_items, shortlist_tag)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurablePage, payload, offset, bytes, committed_tokens)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurablePool, layout, pages)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurableHistory, pool, pages, committed_tokens)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurableState, layout_sha256, payload, offset, bytes)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurableHistoryPrefix, history, frontier)
void to_json(nlohmann::json& j, const DurablePoint& p) {
    j = {{"role",p.role},{"origin",p.origin},{"main_frontier",p.main_frontier},{"rope_delta",p.rope_delta},
         {"identity",p.identity},{"state",p.state},{"histories",p.histories}};
    if (p.mtp_frontier) j["mtp_frontier"] = *p.mtp_frontier;
    if (p.ple_raw_tail) j["ple_raw_tail"] = *p.ple_raw_tail;
}
void from_json(const nlohmann::json& j, DurablePoint& p) {
    j.at("role").get_to(p.role); j.at("origin").get_to(p.origin);
    j.at("main_frontier").get_to(p.main_frontier); j.at("rope_delta").get_to(p.rope_delta);
    j.at("identity").get_to(p.identity); j.at("state").get_to(p.state); j.at("histories").get_to(p.histories);
    if (j.contains("mtp_frontier")) p.mtp_frontier = j.at("mtp_frontier").get<std::uint32_t>();
    if (j.contains("ple_raw_tail")) p.ple_raw_tail = j.at("ple_raw_tail").get<std::array<std::int32_t,2>>();
}
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(DurableCheckpointSet, architecture, native_codec,
    state_layout_sha256, endpoint, points, identities, histories, states, pools, payloads)
} // namespace ninfer::runtime


namespace ninfer::models::context::durable {
using namespace runtime;
namespace {
bool digest(std::string_view text) {
    return text.size() == 64 && text.find_first_not_of("0123456789abcdef") == text.npos;
}
std::string json_hash(const nlohmann::json& json) {
    const auto bytes = json.dump();
    return crypto::sha256_hex(crypto::sha256(std::as_bytes(std::span(bytes))));
}
// Defuse oversized declared lengths and hostile nesting before handing a document to the DOM.
// No allocation, recursion depth bounded by the deepest K1 field, no indefinite/binary/tag items.
class Shape {
public:
    Shape(std::span<const std::byte> bytes,const DurableLimits& limits,
          std::vector<std::size_t>* hashes=nullptr)
        : data(bytes), limits(limits), hashes(hashes), total(bytes.size()) {}
    void scan(unsigned depth = 0, std::string_view key = {}) {
        require(depth <= 12 && !data.empty(), "invalid native CBOR depth or size");
        const auto first = take();
        const auto major = first >> 5;
        require(major < 6 && major != 2, "unsupported native CBOR type");
        auto count = argument(first);
        if (depth==0) require(major==5 && count==11,"invalid native document shape");
        if (depth==1) {
            if (key=="points" || key=="states" || key=="identities")
                require(major==4 && count && count<=std::min(limits.max_points,kDurableMaxPoints),"native point table limit",DurableReason::MetadataLimit);
            else if (key=="histories")
                require(major==4 && count<=2ULL*std::min(limits.max_points,kDurableMaxPoints),"native history table limit",DurableReason::MetadataLimit);
            else if (key=="pools")
                require(major==4 && count && count<=2,"invalid pool count");
            else if (key=="payloads")
                require(major==4 && count<std::min(limits.max_files,kDurableMaxFiles),"native file limit",DurableReason::MetadataLimit);
        }
        if (major < 2) return;
        require(count <= data.size(), "native count exceeds input");
        if (major == 5) {
            require(count <= data.size()/2, "native map count exceeds input");
            std::string_view previous;
            while (count--) {
                require(!data.empty(),"truncated native map");
                const auto h=take();
                require((h>>5)==3,"non-text native key");
                const auto n=argument(h);
                require(n && n<=data.size(),"invalid native key length");
                std::string_view name(reinterpret_cast<const char*>(data.data()),n);
                require(name>previous && std::all_of(name.begin(),name.end(),[](unsigned char c){return c>0 && c<128;}),
                        "noncanonical native key");
                data=data.subspan(n);
                scan(depth+1,name);
                previous=name;
            }
        } else if (major==3) {
            if (hashes && key=="sha256") {
                require(count==64,"invalid digest width");
                hashes->push_back(total-data.size());
            }
            data=data.subspan(count);
        } else {
            while(count--) scan(depth+1);
        }
    }
    std::span<const std::byte> data;
private:
    const DurableLimits& limits;
    std::vector<std::size_t>* hashes;
    std::size_t total;
    std::uint64_t argument(unsigned header) {
        const auto arg=header&31;
        if (arg<24) return arg;
        require(arg<=27,"indefinite native item");
        const auto size=1U<<(arg-24);
        require(size<=data.size(),"truncated native integer");
        std::uint64_t value=0;
        for (unsigned i=0;i<size;++i) value=value*256+take();
        require(value>=(size==1 ? 24ULL : 1ULL<<(4*size)),"nonminimal native integer");
        return value;
    }
    unsigned take() { auto v = std::to_integer<unsigned>(data.front()); data = data.subspan(1); return v; }
};
} // namespace

void finalize_layout(DurableNativeLayout& layout) {
    require(!layout.state_fields.empty() && layout.state_bytes && std::has_single_bit(layout.state_alignment) &&
            layout.draft_ring.size() <= 1 && !layout.pools.empty(), "incomplete native layout");
    constexpr std::array<std::string_view,13> fields{
        "gdn_conv","gdn_recurrent","main_qsa_raw","main_qsa_coordinates","ple_history",
        "sample_hidden","mtp_conditioning","mtp_qsa_raw","mtp_qsa_coordinates",
        "draft_key","draft_value","draft_key_scale","draft_value_scale"};
    constexpr std::array<std::string_view,5> planes{"key","value","key_scale","value_scale","index_key"};
    const auto width = [](std::string_view dtype) -> unsigned {
        if (dtype=="bf16" || dtype=="fp16") return 2;
        if (dtype=="fp32" || dtype=="i32") return 4;
        if (dtype=="u8" || dtype=="i8" || dtype=="fp8_e4m3fn") return 1;
        throw Error(DurableReason::UnsupportedCodec,"unsupported native dtype");
    };
    std::uint64_t end=0;
    for(const auto& f:layout.state_fields) {
        require(std::find(fields.begin(),fields.end(),f.role)!=fields.end() && f.layers &&
                std::has_single_bit(f.alignment) && f.alignment<=layout.state_alignment &&
                f.offset%f.alignment==0 && f.layer_stride%f.alignment==0 && f.bytes<=f.layer_stride &&
                end<=f.offset && f.offset<=layout.state_bytes &&
                f.layer_stride<=(layout.state_bytes-f.offset)/f.layers,"invalid native state field");
        std::uint64_t size=width(f.dtype);
        for (auto axis:f.shape) { require(axis && size<=UINT64_MAX/axis,"invalid state shape"); size*=axis; }
        require(size==f.bytes,"state field shape and bytes disagree");
        end=f.offset+f.layer_stride*f.layers;
    }
    for(const auto& r:layout.draft_ring)
        require(r.capacity && r.capacity<=r.padded_capacity && r.layers && r.kv_heads && r.head_dim &&
                !r.storage_type.empty() && r.bytes && r.offset<=layout.state_bytes &&
                r.bytes<=layout.state_bytes-r.offset,"invalid native draft ring");
    layout.state_layout_sha256 = json_hash({{"state_bytes",layout.state_bytes},{"state_alignment",layout.state_alignment},
                                            {"state_fields",layout.state_fields},{"draft_ring",layout.draft_ring}});
    for (auto& pool : layout.pools) {
        require(pool.pool_id==&pool-layout.pools.data() && !pool.planes.empty() && pool.layers &&
                pool.kv_heads && pool.head_dim && pool.tokens_per_page==kPagedKVPageSize &&
                std::has_single_bit(pool.alignment) && pool.page_bytes && pool.page_bytes%pool.alignment==0 &&
                pool.host_serialization_stride==pool.page_bytes,"invalid native pool");
        end=0;
        for(const auto& p:pool.planes) {
            require(std::find(planes.begin(),planes.end(),p.role)!=planes.end() && p.layer<pool.layers &&
                    p.leading_extent && p.head_extent && std::has_single_bit(p.alignment) && p.alignment<=pool.alignment &&
                    p.offset%p.alignment==0 && end<=p.offset && p.offset<=pool.page_bytes &&
                    p.tokens_per_row && pool.tokens_per_page%p.tokens_per_row==0 &&
                    p.row_stride==std::uint64_t(p.leading_extent)*width(p.dtype) &&
                    p.row_stride<=p.head_stride/(pool.tokens_per_page/p.tokens_per_row) &&
                    p.head_stride<=(pool.page_bytes-p.offset)/p.head_extent,"invalid native plane");
            end=p.offset+p.head_stride*p.head_extent;
        }
        nlohmann::json doc = pool; doc.erase("layout_sha256"); pool.layout_sha256 = json_hash(doc);
    }
}

std::vector<std::uint8_t> encode(const DurableCheckpointSet& set) {
    nlohmann::json doc = set; doc["format"] = kDurableCheckpointSetFormat;
    return nlohmann::json::to_cbor(doc);
}
std::vector<std::size_t> payload_hash_offsets(std::span<const std::uint8_t> index,
                                             const DurableLimits& limits) {
    std::vector<std::size_t> offsets;
    Shape shape(std::as_bytes(index),limits,&offsets);
    shape.scan();
    return offsets;
}
DurableCheckpointSet decode(std::span<const std::byte> bytes, const DurableLimits& limits) {
    require(bytes.size() <= metadata_limit(limits), "index exceeds metadata limit", DurableReason::MetadataLimit);
    Shape shape(bytes,limits); shape.scan(); require(shape.data.empty(), "trailing native index bytes");
    try {
        const auto* begin = reinterpret_cast<const std::uint8_t*>(bytes.data());
        auto doc = nlohmann::json::from_cbor(begin, begin + bytes.size());
        require(doc.at("format") == kDurableCheckpointSetFormat, "unsupported native format", DurableReason::UnsupportedCodec);
        auto set = doc.get<DurableCheckpointSet>();
        doc = {};
        auto canonical = encode(set);
        require(canonical.size() == bytes.size() && std::equal(canonical.begin(), canonical.end(), begin), "noncanonical native index");
        validate_tables(set,limits);
        validate_identities(set,0); // Digest is domain-independent; adoption uses the loaded domain.
        return set;
    } catch (const nlohmann::json::exception&) { throw Error(DurableReason::InvalidIndex,"invalid native index"); }
}

void validate_tables(const DurableCheckpointSet& s,const DurableLimits& limits) {
    require(s.architecture == "qwen4" && s.native_codec == "qwen4-checkpoint-set/1", "unsupported native codec", DurableReason::UnsupportedCodec);
    require(digest(s.state_layout_sha256) && !s.points.empty() && s.endpoint < s.points.size() &&
            s.points.size() <= std::min(limits.max_points,kDurableMaxPoints) && !s.states.empty() &&
            s.states.size() <= s.points.size() && !s.identities.empty() && s.identities.size() <= s.points.size() &&
            !s.pools.empty() && s.pools.size() <= 2 && s.histories.size() <= s.points.size()*s.pools.size() &&
            s.payloads.size() == s.pools.size()+s.states.size() && s.payloads.size() < std::min(limits.max_files,kDurableMaxFiles), "invalid native table cardinality");
    std::uint64_t total = 0;
    for (std::size_t i=0; i<s.payloads.size(); ++i) {
        const auto& p=s.payloads[i];
        require(digest(p.sha256) && std::has_single_bit(p.alignment) && (i==0 || s.payloads[i-1].path<p.path) && p.bytes <= UINT64_MAX-total, "invalid native descriptor");
        total += p.bytes;
    }
    auto file = [&](std::string path) -> std::size_t {
        const auto it=std::lower_bound(s.payloads.begin(),s.payloads.end(),path,[](const auto& v,const auto& k){return v.path<k;});
        require(it!=s.payloads.end() && it->path==path,"missing native payload"); return it-s.payloads.begin();
    };
    for (std::size_t i=0;i<s.states.size();++i) {
        const auto& st=s.states[i]; auto id=file("engine/state/"+std::to_string(i)+".bin");
        require(st.payload==id && st.bytes && !st.offset && st.bytes==s.payloads[id].bytes && st.layout_sha256==s.state_layout_sha256,"invalid state range");
    }
    std::vector<std::vector<std::uint32_t>> needed(s.pools.size());
    for (std::size_t i=0;i<s.pools.size();++i) {
        const auto& pool=s.pools[i]; const auto& l=pool.layout; auto id=file("engine/kv/"+std::to_string(i)+".bin");
        require(l.pool_id==i && l.tokens_per_page==kPagedKVPageSize && l.page_bytes && l.host_serialization_stride==l.page_bytes &&
                l.alignment==s.payloads[id].alignment && l.page_bytes%l.alignment==0 && digest(l.layout_sha256) &&
                pool.pages.size()<=UINT64_MAX/l.page_bytes && s.payloads[id].bytes==pool.pages.size()*l.page_bytes,"invalid pool geometry");
        needed[i].resize(pool.pages.size());
        for (std::size_t j=0;j<pool.pages.size();++j) {
            const auto& p=pool.pages[j]; require(p.payload==id && p.offset==j*l.page_bytes && p.bytes==l.page_bytes &&
                p.committed_tokens && p.committed_tokens<=l.tokens_per_page,"invalid page extent");
        }
    }
    std::vector<bool> states(s.states.size()), identities(s.identities.size()), used(s.histories.size());
    std::vector<std::uint32_t> coverage(s.histories.size());
    for (std::size_t i=0;i<s.points.size();++i) {
        const auto& p=s.points[i]; require((p.role==DurablePointRole::Continuation || p.role==DurablePointRole::LongAnchor || p.role==DurablePointRole::InputReplay) &&
            (p.origin==DurablePointOrigin::Intermediate || p.origin==DurablePointOrigin::Semantic) &&
            (p.role==DurablePointRole::Continuation)==(i==s.endpoint) &&
            p.identity<s.identities.size() && p.state<s.states.size() && p.main_frontier &&
            p.main_frontier==s.identities[p.identity].ledger.size() && p.histories.size()==s.pools.size() &&
            bool(p.mtp_frontier)==(s.pools.size()==2) && (!p.mtp_frontier || *p.mtp_frontier==p.main_frontier-1),"invalid point frontier");
        states[p.state]=identities[p.identity]=true;
        for (std::size_t j=0;j<p.histories.size();++j) {
            auto h=p.histories[j]; require(h.history<s.histories.size() && s.histories[h.history].pool==j &&
                 h.frontier==(j ? *p.mtp_frontier : p.main_frontier),"invalid point history");
            used[h.history]=true; coverage[h.history]=std::max(coverage[h.history],h.frontier);
        }
    }
    require(std::find(states.begin(),states.end(),false)==states.end() && std::find(identities.begin(),identities.end(),false)==identities.end(),"unreachable identity or state");
    for (std::size_t i=0;i<s.histories.size();++i) {
        const auto& h=s.histories[i]; require(used[i] && coverage[i]==h.committed_tokens,"unreachable history coverage");
        auto remaining=h.committed_tokens; require(h.pages.size()==(remaining ? 1+(remaining-1)/kPagedKVPageSize : 0),"history length differs");
        auto sorted=h.pages; std::sort(sorted.begin(),sorted.end());
        require(std::adjacent_find(sorted.begin(),sorted.end())==sorted.end(),"repeated page in history");
        for (auto id:h.pages) {
            auto count=std::min<std::uint32_t>(remaining,kPagedKVPageSize); remaining-=count;
            require(id<needed[h.pool].size(),"history page out of range"); needed[h.pool][id]=std::max(needed[h.pool][id],count);
        }
    }
    for (std::size_t i=0;i<needed.size();++i) for (std::size_t j=0;j<needed[i].size();++j)
        require(s.pools[i].pages[j].committed_tokens==needed[i][j],"orphan or excess page coverage");
}
void validate(const DurableCheckpointSet& s,const DurableNativeLayout& layout,const DurableLimits& limits) {
    require(s.native_codec==layout.continuation_codec && s.state_layout_sha256==layout.state_layout_sha256 &&
            s.pools.size()==layout.pools.size(),"incompatible native layout",DurableReason::FingerprintMismatch);
    for (std::size_t i=0;i<s.pools.size();++i) require(s.pools[i].layout==layout.pools[i],"incompatible pool layout",DurableReason::FingerprintMismatch);
    validate_tables(s,limits);
    for (const auto& st:s.states) require(st.bytes==layout.state_bytes && s.payloads[st.payload].alignment==layout.state_alignment,"state extent differs");
}
} // namespace ninfer::models::context::durable
