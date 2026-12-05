#include "models/common/context/durable_internal.h"
#include "core/sha256.h"

#include <bit>
#include <charconv>
#include <cmath>

namespace ninfer::models::context::durable {
using namespace runtime;
namespace {
std::string timestamp_word(double value) {
    require(std::isfinite(value), "nonfinite media timestamp");
    constexpr char digits[] = "0123456789abcdef";
    std::string out(16, '0');
    auto bits = std::bit_cast<std::uint64_t>(value);
    for (auto it = out.rbegin(); it != out.rend(); ++it, bits >>= 4) *it = digits[bits & 15];
    return out;
}
std::uint64_t word(std::string_view text, unsigned width) {
    std::uint64_t bits = 0;
    require(text.size()==width && text.find_first_not_of("0123456789abcdef")==text.npos &&
            std::from_chars(text.data(),text.data()+width,bits,16).ec==std::errc{}, "invalid media hex word");
    return bits;
}
crypto::Sha256Digest digest(std::string_view hex) {
    crypto::Sha256Digest out;
    require(hex.size()==2*out.size(), "invalid media digest");
    for (std::size_t i=0;i<out.size();++i) out[i]=word(hex.substr(2*i,2),2);
    return out;
}
struct IdentityInput {
    std::vector<frontend::VisionItem> media;
    std::vector<std::optional<crypto::Sha256Digest>> prep;
    std::vector<MediaIdentityView> events;
    InputIdentityView view;
    explicit IdentityInput(const DurableIdentity& id) {
        const auto n=id.ledger.size();
        require(n && n<=UINT32_MAX && id.token_types.size()==n && id.execution_frontiers.empty(), "incomplete identity ledger");
        view.tokens=TokenView(id.ledger); view.types=id.token_types;
        for (unsigned i=0;i<3;++i) {
            require(id.positions[i].size()==n,"incomplete identity coordinates"); view.positions[i]=id.positions[i];
        }
        media.reserve(id.vision_items.size()); prep.reserve(media.capacity()); events.reserve(media.capacity());
        std::uint64_t patches=0, span_end=0;
        for (const auto& v:id.vision_items) {
            require((v.modality=="image" || v.modality=="video") && v.temporal>0 && v.height>0 && v.width>0 &&
                    !v.token_spans.empty(), "invalid media geometry");
            const auto plane=std::uint64_t(v.height)*v.width;
            require(v.patch_begin==patches && plane<=UINT64_MAX/v.temporal && plane*v.temporal==v.patch_count &&
                    v.patch_count<=UINT64_MAX-patches,"inconsistent media patch range");
            patches+=v.patch_count;
            auto& item=media.emplace_back();
            item.modality=v.modality=="image" ? frontend::Modality::Image : frontend::Modality::Video;
            item.grid={v.temporal,v.height,v.width}; item.patch_begin=v.patch_begin; item.patch_count=v.patch_count;
            item.content_digest=digest(v.content_sha256);
            for (const auto& s:v.timestamps_bits) {
                const auto value=std::bit_cast<double>(word(s,16)); require(std::isfinite(value),"nonfinite media timestamp");
                item.timestamps.push_back(value);
            }
            for (auto s:v.token_spans) {
                require(s.begin>=span_end && s.begin<=n && s.count && s.count<=n-s.begin,"partial or overlapping media identity");
                span_end=std::uint64_t(s.begin)+s.count; item.token_spans.push_back({s.begin,s.count});
            }
            auto& d=prep.emplace_back(); if (v.preparation_sha256) d=digest(*v.preparation_sha256);
            events.push_back({&item,d ? &*d : nullptr});
        }
        view.media=events;
    }
};
} // namespace
DurableIdentity capture_identity(const PrefixStore& store,PrefixId id,std::uint64_t& remaining) {
    DurableIdentity out;
    const auto n=store.frontier(id);
    const auto charge = [&](std::uint64_t count,unsigned minimum_width) {
        require(count<=remaining/minimum_width,"identity exceeds metadata bound",DurableReason::MetadataLimit);
        remaining-=count*minimum_width;
    };
    require(n,"empty identity");
    charge(n,5); // Ledger, types and three coordinates each need at least one encoded byte.
    out.ledger.reserve(n); out.token_types.reserve(n); for (auto& a:out.positions) a.reserve(n);
    store.visit(id,n,[&](TokenId token,std::uint8_t type,auto pos,const MediaIdentityView* event) {
        out.ledger.push_back(token); out.token_types.push_back(type);
        for(unsigned i=0;i<3;++i) out.positions[i].push_back(pos[i]);
        if (!event) return;
        const auto& item=*event->item;
        charge(1,64);
        charge(item.timestamps.size(),17);
        charge(item.token_spans.size(),15);
        if(event->preparation_digest) charge(1,64);
        auto& v=out.vision_items.emplace_back();
        require(item.modality==frontend::Modality::Image || item.modality==frontend::Modality::Video,"unknown media modality");
        v.modality=item.modality==frontend::Modality::Image ? "image" : "video";
        v.temporal=item.grid.temporal; v.height=item.grid.height; v.width=item.grid.width;
        v.patch_begin=item.patch_begin; v.patch_count=item.patch_count; v.content_sha256=crypto::sha256_hex(item.content_digest);
        for (auto stamp:item.timestamps) v.timestamps_bits.push_back(timestamp_word(stamp));
        for (auto s:item.token_spans) {
            require(s.begin<=n && s.count && s.count<=n-s.begin,"partial retained media identity");
            v.token_spans.push_back({std::uint32_t(s.begin),std::uint32_t(s.count)});
        }
        if(event->preparation_digest) v.preparation_sha256=crypto::sha256_hex(*event->preparation_digest);
    });
    out.shortlist_tag=store.key(id).digests;
    return out;
}
void validate_identities(const DurableCheckpointSet& set,std::uint32_t domain) {
    for (const auto& id:set.identities) {
        IdentityInput input(id);
        require(PrefixFingerprints{}.key(domain,input.view,id.ledger.size()).digests==id.shortlist_tag,"identity shortlist differs");
    }
}
PrefixRef rebuild_identity(PrefixStore& store,std::uint32_t domain,const DurableIdentity& id) {
    IdentityInput input(id);
    auto ref=store.prepare(domain,input.view,id.ledger.size());
    require(ref.key().digests==id.shortlist_tag && store.matches(ref.id(),input.view),"rebuilt prefix differs");
    // Prefix matching treats +0 and -0 timestamps as equal. K1 retains their exact bits.
    if (!id.vision_items.empty()) {
        std::size_t index=0;
        store.visit(ref.id(),id.ledger.size(),[&](auto,auto,auto,const MediaIdentityView* m){
            if (!m) return;
            const auto& stamps=id.vision_items.at(index++).timestamps_bits;
            for (std::size_t i=0;i<stamps.size();++i)
                require(timestamp_word(m->item->timestamps[i])==stamps[i],"retained timestamp bits differ");
        });
    }
    return ref;
}
} // namespace ninfer::models::context::durable
