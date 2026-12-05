#include "fixtures/durable/posix_test.h"
#include "serve/checkpoint_policy.h"

using namespace durable_test;
using namespace ninfer::serve;
using Reason = ninfer::runtime::DurableReason;
using Source = CheckpointProgressSource;

int main() {
    return run([] {
        // A compacted lineage still advances an existing durable name below auto-save minimum.
        check(!checkpoint_worth_saving(32767, 32768, false) &&
              checkpoint_worth_saving(32768, 32768, false) &&
              checkpoint_worth_saving(32767, 32768, true), "auto-save lost threshold/compaction policy");
        check(checkpoint_retry_progress(Reason::Capacity, false) == Source::EngineOrStorage &&
              checkpoint_retry_progress(Reason::IoUnavailable, false) == Source::Storage &&
              checkpoint_retry_progress(Reason::StalePublication, false) == Source::EngineOrPublication &&
              checkpoint_retry_progress(Reason::TransactionBusy, true) == Source::Publication,
              "refusals do not select their distinct progress sources");
        for (const auto missing : {Reason::RequiredResponseMissing, Reason::NoSessionRecords, Reason::SessionNotIndexed,
                                   Reason::OriginRequired, Reason::MetadataLimit, Reason::Quota})
            check(checkpoint_retry_progress(missing, false) == Source::None,
                  "terminal refusal armed an automatic retry");
    });
}
