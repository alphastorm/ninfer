#include "models/common/context/durable_stream.h"
#include "core/sha256.h"
#include <map>
#include <bit>
#include <cstring>

namespace ninfer::models::context::durable {
using namespace runtime;
namespace {
std::vector<ByteRun> page_runs(const DurableKvPoolLayout& l, std::uint32_t coverage) {
    std::vector<ByteRun> runs;
    for (const auto& p:l.planes) {
        require(p.tokens_per_row && l.tokens_per_page%p.tokens_per_row==0 && p.row_stride && p.head_extent &&
                p.row_stride<=p.head_stride/(l.tokens_per_page/p.tokens_per_row) && p.offset<=l.page_bytes &&
                p.head_stride<=(l.page_bytes-p.offset)/p.head_extent, "invalid loaded plane extent");
        const auto bytes=(coverage/p.tokens_per_row)*p.row_stride;
        if (!bytes) continue;
        for (unsigned head=0;head<p.head_extent;++head) {
            auto offset=p.offset+head*p.head_stride;
            if (!runs.empty() && offset==runs.back().offset+runs.back().bytes) runs.back().bytes+=bytes;
            else runs.push_back({offset,bytes});
        }
    }
    return runs;
}
void check_runs(std::span<const ByteRun> runs,std::uint64_t bytes) {
    std::uint64_t end=0;
    for (auto r:runs) {
        require(r.bytes && r.offset>=end && r.offset<=bytes && r.bytes<=bytes-r.offset,"invalid initialized byte range");
        end=r.offset+r.bytes;
    }
}
// Coalesce all plane/head runs in a staging window into one sequential file operation.
template<class F>
void blocks(std::span<const ByteRun> runs, std::uint64_t bytes, std::size_t window, F&& visit) {
    for (std::uint64_t pos = 0; pos < bytes;) {
        const auto n = std::min<std::uint64_t>(bytes - pos, window);
        std::size_t count = 0;
        while (count < runs.size() && runs[count].offset < pos+n) ++count;
        visit(pos,n,runs.first(count));
        if (count && runs[count-1].offset+runs[count-1].bytes > pos+n) --count;
        runs = runs.subspan(count);
        pos += n;
    }
}
template<class F>
void segments(std::span<const ByteRun> runs, std::uint64_t pos, std::uint64_t n, F&& visit) {
    auto cursor = pos;
    for (const auto& run : runs) {
        const auto begin = std::max(run.offset,pos);
        const auto end = std::min(run.offset+run.bytes,pos+n);
        if (begin > cursor) visit(cursor-pos,begin-cursor,nullptr);
        visit(begin-pos,end-begin,&run);
        cursor = end;
    }
    if (cursor < pos+n) visit(cursor-pos,pos+n-cursor,nullptr);
}
void read_exact(const ContinuationCheckpointReader& reader,std::string_view path,std::uint64_t offset,std::span<std::byte> to) {
    if (!reader.read_file(path,offset,to)) throw Error(reader.failure_reason(),"native payload read failed");
}
void check_descriptor(const ContinuationCheckpointReader& reader,const DurablePayload& expected) {
    auto actual=reader.file_descriptor(expected.path);
    require(actual && *actual==expected && reader.file_size(expected.path)==expected.bytes,"authenticated native descriptor differs");
}

void check_finite_words(std::span<const std::byte> bytes, std::uint64_t offset,
                        std::uint16_t mask, std::uint16_t& low) {
    bool bad = false;
    if (offset & 1) {
        bad = ((low | std::to_integer<unsigned>(bytes.front()) << 8) & mask) == mask;
        bytes = bytes.subspan(1);
    }
    while (bytes.size() >= 2) {
        std::uint16_t word;
        std::memcpy(&word, bytes.data(), sizeof(word));
        bad |= (word & mask) == mask;
        bytes = bytes.subspan(2);
    }
    if (!bytes.empty()) low = std::to_integer<unsigned>(bytes.front());
    require(!bad, "non-finite retained checkpoint state");
}
} // namespace

Streams::Streams(const DurableCheckpointSet& set,const DurableNativeLayout& layout,StateRuns runs)
    : files(set.payloads.size()), patterns(std::move(runs)) {
    static_assert(std::endian::native==std::endian::little);
    require(patterns.size()==set.states.size(),"incomplete state visibility");
    for (std::uint32_t i=0;i<set.states.size();++i) {
        const auto& s=set.states[i]; check_runs(patterns[i],s.bytes);
        require(!patterns[i].empty(),"no committed StateImage cells");
        auto field = layout.state_fields.begin();
        for (auto r : patterns[i]) {
            while (r.bytes) {
                while (field != layout.state_fields.end() &&
                       r.offset >= field->offset + field->layer_stride*field->layers) ++field;
                require(field != layout.state_fields.end() && r.offset >= field->offset,
                        "state visibility crosses field padding");
                const auto within = (r.offset-field->offset)%field->layer_stride;
                require(within < field->bytes,"state visibility crosses layer padding");
                const auto n = std::min(r.bytes,field->bytes-within);
                r.offset += n;
                r.bytes -= n;
            }
        }
        files.at(s.payload).push_back({i,UINT32_MAX,s.offset,s.bytes,i});
    }
    for (const auto& pool:set.pools) {
        std::map<std::uint32_t,std::size_t> coverage;
        for (std::uint32_t i=0;i<pool.pages.size();++i) {
            const auto& p=pool.pages[i]; auto [it,fresh]=coverage.try_emplace(p.committed_tokens,patterns.size());
            if (fresh) { patterns.push_back(page_runs(pool.layout,p.committed_tokens)); check_runs(patterns.back(),p.bytes); }
            files.at(p.payload).push_back({i,pool.layout.pool_id,p.offset,p.bytes,it->second});
        }
    }
}

DurableCheckpointSet read_index(const ContinuationCheckpointReader& reader,const DurableLimits& limits) {
    constexpr std::string_view path="engine/index.cbor";
    const auto desc=reader.file_descriptor(path);
    require(desc && desc->path==path && desc->alignment==1 && desc->bytes && desc->bytes==reader.file_size(path),"missing native index descriptor");
    require(desc->bytes<=metadata_limit(limits),"native index too large",DurableReason::MetadataLimit);
    require(limits.staging_bytes,"empty read window",DurableReason::StagingLimit);
    std::vector<std::byte> bytes(desc->bytes);
    for (std::size_t pos=0;pos<bytes.size();) {
        auto dst=std::span(bytes).subspan(pos,std::min<std::uint64_t>(limits.staging_bytes,bytes.size()-pos));
        read_exact(reader,path,pos,dst); pos+=dst.size();
    }
    require(crypto::sha256_hex(crypto::sha256(bytes))==desc->sha256,"index digest differs",DurableReason::PayloadDigestMismatch);
    auto set = decode(bytes,limits);
    for (const auto& payload : set.payloads) check_descriptor(reader,payload);
    return set;
}
void read_payloads(const DurableCheckpointSet& set,const Streams& streams,const ContinuationCheckpointReader& reader,
                   std::span<std::byte> window,RecordTransfer* transfer,const Bindings* bindings,std::stop_token stop) {
    require(!window.empty(),"empty read window",DurableReason::StagingLimit);
    // The same payloads may be referenced by different identities, endpoint roles or metadata.
    // A second reader must attest the actual index from which this plan was prepared, too.
    {
        const auto bytes=encode(set);
        check_descriptor(reader,{"engine/index.cbor",bytes.size(),
                                 crypto::sha256_hex(crypto::sha256(std::as_bytes(std::span(bytes)))),1});
    }
    for (const auto& desc:set.payloads) check_descriptor(reader,desc);
    const auto check_stop = [&] {
        if (stop.stop_requested()) throw Error(DurableReason::Cancelled,"checkpoint import cancelled");
    };
    const auto read_chunk = [&](const auto& path, std::uint64_t offset, std::span<std::byte> dst) {
        check_stop();
        read_exact(reader,path,offset,dst);
    };
    for (std::size_t i=0;i<streams.files.size();++i) {
        const auto& desc=set.payloads[i];
        if (!desc.bytes) read_chunk(desc.path,0,{});
        std::size_t j=0;
        for (const auto& r:streams.files[i]) {
            std::span<std::byte> dest;
            if (transfer) {
                dest=transfer->host_destination(bindings->at(i).at(j++));
                require(dest.size()==r.bytes,"Host destination extent differs");
            }
            std::uint16_t low = 0;
            blocks(streams.patterns[r.pattern],r.bytes,window.size(),[&](auto pos,auto n,auto runs){
                auto dst=transfer ? dest.subspan(pos,n) : window.first(n);
                read_chunk(desc.path,r.offset+pos,dst);
                segments(runs,pos,n,[&](auto off,auto size,const ByteRun* live) {
                    if (live) {
                        if (live->finite_exponent_mask)
                            check_finite_words(dst.subspan(off, size), pos + off,
                                               live->finite_exponent_mask, low);
                        return;
                    }
                    const auto gap = dst.subspan(off,size);
                    require(std::all_of(gap.begin(),gap.end(),[](auto b){return b==std::byte{};}),"nonzero native padding");
                });
            });
        }
    }
    check_stop();
    if (!reader.verify_complete()) throw Error(reader.failure_reason(),"native delivery incomplete");
}
void validate_payloads(const DurableCheckpointSet& set,const ContinuationCheckpointReader& reader,
                       const DurableNativeLayout& layout,const StateRuns& visibility,std::span<std::byte> staging) {
    validate(set,layout,{}); read_payloads(set,Streams(set,layout,visibility),reader,staging);
}
void write_payloads(DurableCheckpointSet& set,const Streams& streams,ContinuationCheckpointWriter& writer,
                    std::span<std::byte> window,RecordTransfer& transfer,const Bindings& bindings) {
    require(!window.empty(),"empty write window",DurableReason::StagingLimit);
    for (std::size_t i=0;i<set.payloads.size();++i) {
        auto& desc=set.payloads[i]; crypto::Sha256 hash; std::size_t j=0;
        if (!desc.bytes) require(writer.write_file(desc.path,0,0,{},desc.alignment),"empty pool write failed",DurableReason::IoUnavailable);
        for (const auto& r:streams.files[i]) {
            const auto binding=bindings.at(i).at(j++);
            blocks(streams.patterns[r.pattern],r.bytes,window.size(),[&](auto pos,auto n,auto runs){
                auto dst=window.first(n);
                segments(runs,pos,n,[&](auto off,auto size,const ByteRun* live) {
                    auto part=dst.subspan(off,size);
                    if(live) transfer.read(binding,pos+off,part);
                    else std::fill(part.begin(),part.end(),std::byte{});
                });
                hash.update(dst);
                require(writer.write_file(desc.path,r.offset+pos,desc.bytes,dst,desc.alignment),"native payload write failed",DurableReason::IoUnavailable);
            });
        }
        desc.sha256=crypto::sha256_hex(hash.finish());
    }
}
} // namespace ninfer::models::context::durable
