#include "product/config/options.h"
#include "product/logging/configuration.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {

namespace fs = std::filesystem;
using ninfer::product::ConstraintKind;

ninfer::product::CliOptions parse(std::vector<std::string> arguments) {
    std::vector<char*> argv;
    for (auto& argument : arguments) argv.push_back(argument.data());
    return ninfer::product::parse_cli_options(static_cast<int>(argv.size()), argv.data());
}

ninfer::product::ServeOptions serve(std::vector<std::string> arguments) {
    std::vector<char*> argv;
    for (auto& argument : arguments) argv.push_back(argument.data());
    return ninfer::product::parse_serve_options(static_cast<int>(argv.size()), argv.data());
}

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template <class Function>
std::string rejection(Function&& function) {
    try {
        function();
    } catch (const std::invalid_argument& error) { return error.what(); }
    throw std::runtime_error("invalid configuration was accepted");
}

struct Files {
    fs::path root = fs::path(NINFER_SOURCE_DIR) / ".agent-tmp" /
                    ("config-test-" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

    Files() { fs::create_directories(root); }

    ~Files() {
        std::error_code error;
        fs::remove_all(root, error);
    }

    fs::path write(std::string_view source, std::string_view name = "test.toml") const {
        const auto path = root / name;
        std::ofstream file(path, std::ios::binary);
        file << source;
        if (!file) throw std::runtime_error("cannot write configuration fixture");
        return path;
    }
};

void test_ple_placement(const Files& files) {
    const auto path = files.write("[model]\npath = \"model.ninfer\"\n"
                                  "[engine]\nple_placement = \"host\"\n");
    using ninfer::PlePlacement;
    require(parse({"ninfer", "model.ninfer", "--prompt", "hello"}).launch.engine.ple_placement ==
                PlePlacement::Auto,
            "default PLE placement differs");
    const auto config = parse({"ninfer", "--config", path.string(), "--prompt", "hello"});
    require(config.launch.engine.ple_placement == PlePlacement::Host, "TOML did not select Host");
    using namespace ninfer::product;
    const auto rendered = format_configuration(configuration_view(config));
    require(rendered.find("ple_placement") != std::string::npos &&
                rendered.find("host", rendered.find("ple_placement")) != std::string::npos,
            "startup config omitted Host placement");
    for (const auto [name, expected] : {std::pair{"auto", PlePlacement::Auto},
                                        {"host", PlePlacement::Host},
                                        {"disk", PlePlacement::Disk}}) {
        require(parse({"ninfer", "--config", path.string(), "--prompt", "hello", "--ple-placement",
                       name})
                        .launch.engine.ple_placement == expected,
                "CLI PLE placement did not override TOML");
    }
    require(rejection([] {
                (void)parse(
                    {"ninfer", "model.ninfer", "--prompt", "hello", "--ple-placement", "gpu"});
            }).find("ple-placement") != std::string::npos,
            "invalid PLE placement lacked an option diagnostic");
}

void test_arguments() {
    const auto defaults = parse({"ninfer", "--prompt", "hello", "model.ninfer"});
    const auto& engine  = defaults.launch.engine;
    require(engine.max_context == 8192 &&
                engine.linear_state_dtype == ninfer::LinearStateDType::Float32 &&
                engine.context_capacity.mode == ninfer::ContextCapacityMode::Automatic &&
                engine.memory_headroom_bytes == (512ULL << 20),
            "shared context defaults differ");
    require(!engine.context_cache.enabled && engine.context_cache.host_capacity_bytes == 0,
            "CLI cache defaults differ");
    require(defaults.launch.generation.max_tokens == 128 &&
                defaults.launch.generation.sampling.seed == 0,
            "CLI generation defaults differ");
    const auto resources =
        parse({"ninfer", "model.ninfer", "--prompt", "hello", "--max-concurrency", "4",
               "--context-capacity", "2GiB", "--host-cache-capacity", "64MiB", "--prefix-reuse",
               "--preserve-thinking", "--cuda-graph=false", "--linear-state-dtype", "bf16"});
    require(resources.launch.engine.context_capacity.explicit_bytes == (2ULL << 30) &&
                resources.launch.engine.context_cache.host_capacity_bytes == (64ULL << 20) &&
                resources.launch.engine.context_cache.enabled &&
                resources.launch.engine.linear_state_dtype == ninfer::LinearStateDType::BFloat16 &&
                !resources.launch.engine.use_cuda_graph &&
                resources.launch.generation.preserve_thinking == true,
            "explicit resources were overwritten");
    require(parse({"ninfer", "--config", "does-not-exist.toml", "--help"}).help_requested,
            "help accessed the configuration file");
    require(parse({"ninfer", "model.ninfer", "--prompt", "--help"}).prompt == "--help",
            "an option value was interpreted as help");
    require(parse({"ninfer", "--prompt", "x", "--", "-model.ninfer"})
                    .launch.engine.artifact_path.filename() == "-model.ninfer",
            "option terminator did not preserve positional input");
    for (auto suffix :
         std::vector<std::vector<std::string>>{{"--prefill-chunk", "0"},
                                               {"--prefill-chunk", "129"},
                                               {"--prefill-chunk", "auto"},
                                               {"--thinking-budget", "0"},
                                               {"--thinking-budget", "8", "--no-thinking"},
                                               {"--reasoning-effort", "high", "--no-thinking"},
                                               {"--regex", "a", "--choice", "b"},
                                               {"--prompt", "other", "--messages", "messages.json"},
                                               {"--seed", "18446744073709551616"},
                                               {"--temperature", "nan"},
                                               {"--linear-state-dtype", "fp16"},
                                               {"--spec", "dflash2", "--draft-tokens", "16"}}) {
        std::vector<std::string> args{"ninfer", "model.ninfer", "--prompt", "hello"};
        args.insert(args.end(), suffix.begin(), suffix.end());
        rejection([&] { parse(args); });
    }
    const auto literals = parse({"ninfer", "model.ninfer", "--prompt", "hello", "--choice", "",
                                 "--choice", "a|b", "--choice", "你好"});
    require(literals.constraint.kind == ConstraintKind::Choice &&
                literals.constraint.choices == std::vector<std::string>{"", "a|b", "你好"},
            "literal choices changed");
    require(parse({"ninfer", "model.ninfer", "--prompt", "x", "--regex", ""}).constraint.kind ==
                ConstraintKind::Regex,
            "empty regex was treated as absent");
    for (const auto* backend : {"mtp", "dflash", "dflash2"}) {
        const auto configured = parse({"ninfer", "model.ninfer", "--prompt", "x", "--spec", backend,
                                       "--draft-tokens", "3", "--vision"});
        require(configured.launch.engine.speculative.draft_tokens == 3 &&
                    configured.launch.engine.enable_vision,
                "speculative and Vision controls were not retained");
    }
}

void test_speculative_length_policy(const Files& files) {
    using ninfer::SpeculativeLengthPolicy;
    using namespace ninfer::product;
    require(ninfer::EngineOptions{}.speculative.length_policy == SpeculativeLengthPolicy::Adaptive,
            "C++ length policy default differs");
    const auto path = files.write(R"(
model.path = 'model.ninfer'
cli.prompt = 'hello'
speculative.backend = 'mtp'
speculative.draft_tokens = 3
)");
    for (const auto entry : {EntryPoint::Cli, EntryPoint::Serve, EntryPoint::Bench}) {
        const auto parse_shared = [&](std::vector<std::string> arguments) {
            std::vector<char*> argv;
            for (auto& argument : arguments) argv.push_back(argument.data());
            return parse_launch_options(static_cast<int>(argv.size()), argv.data(), entry).launch;
        };
        const auto expected = entry == EntryPoint::Cli ? SpeculativeLengthPolicy::Fixed
                                                       : SpeculativeLengthPolicy::Adaptive;
        const auto other    = entry == EntryPoint::Cli ? "adaptive" : "fixed";
        const auto defaults = parse_shared({"ninfer", "--config", path.string()});
        require(defaults.engine.speculative.length_policy == expected,
                "entry-point length policy default differs");
        const auto override =
            parse_shared({"ninfer", "--config", path.string(), "--spec-length-policy", other});
        require(override.engine.speculative.length_policy != expected,
                "entry-point parser ignored the policy override");
        const auto view = configuration_view(override, entry);
        const auto head =
            std::ranges::find(view.items, "speculative.proposal_head", &ConfigurationItem::key);
        const auto policy =
            std::ranges::find(view.items, "speculative.length_policy", &ConfigurationItem::key);
        require(head != view.items.end() && policy != view.items.end() && policy == head + 1 &&
                    std::get<std::string>(policy->value) == other &&
                    policy->source.kind == ConfigSourceKind::CommandLine,
                "configuration view lost the effective policy, order, or source");
    }

    for (const auto* value : {"adaptive", "fixed"}) {
        const auto message = rejection([&] {
            parse({"ninfer", "--config", path.string(), "--spec", "none", "--spec-length-policy",
                   value});
        });
        require(message.find("--spec-length-policy") != std::string::npos &&
                    message.find("disabled speculative backend requires default length policy") !=
                        std::string::npos,
                "same-layer conflict lost the length policy diagnostic");
    }
    const auto invalid = rejection(
        [&] { parse({"ninfer", "--config", path.string(), "--spec-length-policy", "auto"}); });
    require(invalid.find("--spec-length-policy") != std::string::npos,
            "invalid length policy lost the field diagnostic");
    const auto disabled = parse(
        {"ninfer", "--config", path.string(), "--spec", "none", "--spec-length-policy", "default"});
    require(disabled.launch.engine.speculative.length_policy == SpeculativeLengthPolicy::Fixed,
            "default policy was rejected or failed to resolve with disabled speculation");

    files.write(R"(
model.path = 'model.ninfer'
cli.prompt = 'hello'
speculative.backend = 'dflash2'
speculative.draft_tokens = 7
speculative.length_policy = 'adaptive'
speculative.save_cost_table = 'first.json'
)");
    const auto pin = parse({"ninfer", "--config", path.string(), "--spec-cost-table", "chosen.json"});
    require(pin.launch.engine.speculative_cost_table.path.filename() == "chosen.json" &&
                pin.launch.engine.save_speculative_cost_table.empty(),
            "a CLI input table did not replace the configured calibration export");
    const auto off = parse({"ninfer", "--config", path.string(), "--spec", "none"});
    require(off.launch.engine.save_speculative_cost_table.empty(),
            "disabling speculation retained an inherited calibration export");
    rejection([&] { parse({"ninfer", "--config", path.string(), "--spec-length-policy", "fixed"}); });

    files.write(R"(
model.path = 'model.ninfer'
cli.prompt = 'hello'
speculative.backend = 'none'
speculative.length_policy = 'fixed'
)");
    const auto conflict = rejection([&] { parse({"ninfer", "--config", path.string()}); });
    require(conflict.find("speculative.length_policy") != std::string::npos &&
                conflict.find("disabled speculative backend requires default length policy") !=
                    std::string::npos,
            "file policy conflict lost the length policy diagnostic");
}

void test_speculative_cost_table_options(const Files& files) {
    using namespace ninfer;
    using namespace ninfer::product;
    const std::string digest(64, 'a');
    const auto path = files.write(
        "model.path = 'model.ninfer'\nspeculative.backend = 'dflash2'\n"
        "speculative.draft_tokens = 7\nspeculative.cost_table = 'prices.json'\n"
        "speculative.cost_table_on_refusal = 'adaptive'\nspeculative.cost_table_sha256 = '" +
        digest + "'\n");
    const auto from = [&](std::initializer_list<std::string> extra) {
        std::vector<std::string> args{"ninfer-serve", "--config", path.string()};
        args.insert(args.end(), extra);
        return serve(std::move(args));
    };
    const auto file = from({});
    const auto& pin = file.launch.engine.speculative_cost_table;
    require(pin.path == files.root / "prices.json" && pin.sha256 == digest &&
                pin.on_refusal == SpeculativeCostTablePolicy::Adaptive,
            "relative TOML pin lost its digest or policy");
    const auto strict = from({"--spec-cost-table-on-refusal=error"});
    const auto& strict_pin = strict.launch.engine.speculative_cost_table;
    require(strict_pin.path == pin.path && strict_pin.sha256 == digest &&
                strict_pin.on_refusal == SpeculativeCostTablePolicy::Error,
            "policy-only override changed the table or digest");
    const auto view = configuration_view(strict);
    const auto resolved = std::ranges::find(view.items, "speculative.cost_table_on_refusal",
                                            &ConfigurationItem::key);
    require(resolved != view.items.end() && std::get<std::string>(resolved->value) == "error" &&
                resolved->source.kind == ConfigSourceKind::CommandLine,
            "normalized configuration lost the effective pin posture");
    const auto other = from({"--spec-cost-table", "other.json"});
    const auto& other_pin = other.launch.engine.speculative_cost_table;
    require(other_pin.path.filename() == "other.json" && other_pin.sha256.empty() &&
                other_pin.on_refusal == SpeculativeCostTablePolicy::Error,
            "replacement table inherited another table's controls");
    const auto changed_digest = std::string(64, 'b');
    for (const auto& [sha256, policy] :
         {std::pair{changed_digest, SpeculativeCostTablePolicy::Error},
          {digest, SpeculativeCostTablePolicy::Adaptive}}) {
        const auto override = from({"--spec-cost-table-sha256", sha256});
        const auto& selected = override.launch.engine.speculative_cost_table;
        require(selected.path == pin.path && selected.sha256 == sha256 &&
                    selected.on_refusal == policy,
                "digest-only override did not scope refusal policy to the selected bytes");
    }
    const auto opted_in = from({"--spec-cost-table-sha256", changed_digest,
                                "--spec-cost-table-on-refusal=adaptive"});
    const auto& rotated = opted_in.launch.engine.speculative_cost_table;
    require(rotated.path == pin.path && rotated.sha256 == changed_digest &&
                rotated.on_refusal == SpeculativeCostTablePolicy::Adaptive,
            "explicit policy was not applied to a digest-only rotation");
    const auto replaced = from({"--spec-cost-table=other.json", "--spec-cost-table-sha256",
                                changed_digest, "--spec-cost-table-on-refusal=adaptive"});
    require(replaced.launch.engine.speculative_cost_table.sha256 == changed_digest &&
                replaced.launch.engine.speculative_cost_table.on_refusal ==
                    SpeculativeCostTablePolicy::Adaptive,
            "explicit CLI import controls were not applied to the replacement");
    for (auto args : {std::initializer_list<std::string>{"--spec", "none"},
                      {"--save-spec-cost-table", "new.json"}}) {
        const auto replaced = from(args);
        const auto& dropped = replaced.launch.engine.speculative_cost_table;
        require(dropped.path.empty() && dropped.sha256.empty() &&
                    dropped.on_refusal == SpeculativeCostTablePolicy::Error,
                "disabling or replacing an import retained its controls");
    }
    for (const auto& [args, diagnostic] :
         {std::pair{std::vector<std::string>{"--spec-cost-table-sha256", std::string(64, 'A')},
                    "lowercase SHA-256"},
          {{"--spec-cost-table-on-refusal", "ignore"}, "invalid enum"},
          {{"--spec-cost-table-on-refusal", "error"}, "requires an input cost table"},
          {{"--spec-cost-table-sha256=" + digest}, "requires an input cost table"},
          {{"--save-spec-cost-table", "new.json", "--spec-cost-table-on-refusal", "adaptive"},
           "cannot be used for capture"},
          {{"--save-spec-cost-table", "new.json", "--spec-cost-table-sha256=" + digest},
           "cannot be used for capture"},
          {{"--save-spec-cost-table", "new.json", "--spec-cost-table", "prices.json"},
           "choose either an input or an output"},
          {{"--spec-cost-table", "prices.json", "--spec-length-policy", "fixed"},
           "require an enabled adaptive speculative backend"}}) {
        std::vector<std::string> command{"ninfer-serve", "model.ninfer", "--spec", "dflash2",
                                         "--draft-tokens", "7"};
        command.insert(command.end(), args.begin(), args.end());
        require(rejection([&] { (void)serve(command); }).find(diagnostic) != std::string::npos,
                "cost table option conflict lacked its diagnostic");
    }
    const auto capture = files.write(
        "model.path = 'model.ninfer'\nspeculative.backend = 'dflash2'\n"
        "speculative.save_cost_table = 'new.json'\nspeculative.cost_table_on_refusal = 'adaptive'\n");
    require(rejection([&] { (void)serve({"ninfer-serve", "--config", capture.string()}); })
                .find("cannot be used for capture") != std::string::npos,
            "TOML allowed adaptive capture");
}

void test_memory_headroom(const Files& files) {
    using namespace ninfer::product;
    const auto path = files.write(R"(
model.path = 'model.ninfer'
engine.context_capacity = '2GiB'
engine.memory_headroom = '768MiB'
cli.prompt = 'hello'
)");
    for (const auto entry :
         {EntryPoint::Cli, EntryPoint::Serve, EntryPoint::Bench, EntryPoint::Perplexity}) {
        const auto parse_shared = [&](std::vector<std::string> arguments) {
            std::vector<char*> argv;
            for (auto& argument : arguments) argv.push_back(argument.data());
            return parse_launch_options(static_cast<int>(argv.size()), argv.data(), entry);
        };
        const auto file = parse_shared({"ninfer", "--config", path.string()});
        require(file.launch.engine.memory_headroom_bytes == (768ULL << 20) &&
                    file.launch.engine.context_capacity.explicit_bytes == (2ULL << 30),
                "file headroom was lost with explicit Context capacity");
        for (const auto* capacity : {"auto", "2GiB"}) {
            if (entry == EntryPoint::Serve) {
                require(rejection([&] {
                            parse_shared({"ninfer-serve", "--config", path.string(),
                                          "--memory-headroom", "0B", "--context-capacity", capacity});
                        }).find("at least 256MiB") != std::string::npos,
                        "server headroom floor was bypassed by the context capacity policy");
                continue;
            }
            const auto overridden =
                parse_shared({"ninfer", "--config", path.string(), "--memory-headroom", "0B",
                              "--context-capacity", capacity});
            require(overridden.launch.engine.memory_headroom_bytes == 0,
                    "Context policy reset explicit zero headroom");
            bool shown = false;
            for (const auto& item : configuration_view(overridden.launch, entry).items) {
                if (item.key != "engine.memory_headroom") continue;
                shown = std::get<std::uint64_t>(item.value) == 0 &&
                        item.unit == ConfigurationUnit::Bytes &&
                        item.source.kind == ConfigSourceKind::CommandLine;
            }
            require(shown, "startup configuration lost effective headroom or its source");
        }
        const auto fractional =
            parse_shared({"ninfer", "--config", path.string(), "--memory-headroom", "0.25GiB"});
        require(fractional.launch.engine.memory_headroom_bytes == (256ULL << 20),
                "headroom quantity lost exact bytes");
    }
    for (const auto* value : {"-1", "auto", "1.1B", "18446744073709551616B"}) {
        rejection([&] { serve({"ninfer-serve", "model.ninfer", "--memory-headroom", value}); });
    }
}

void test_serve_api_key_file(const Files& files) {
    using namespace ninfer::product;
    const auto key = files.write("private-value\r\n", "credential-file");
    const auto key_path = key.string();
    const auto cfg = files.write("model.path = 'model.ninfer'\n"
                                 "server.api_key_file = 'credential-file'\n");
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"ninfer-serve", "--config", cfg.string()},
             {"ninfer-serve", "model.ninfer", "--api-key-file", key_path},
             {"ninfer-serve", "model.ninfer", "--api-key-file=" + key_path}}) {
        const auto options = serve(args);
        require(options.api_key == "private-value", "CRLF key file did not reach authentication");
        const auto view = configuration_view(options);
        const auto rendered = format_configuration(view);
        require(rendered.find("private-value") == std::string::npos &&
                    rendered.find("credential-file") == std::string::npos &&
                    rendered.find("configured") != std::string::npos &&
                    std::none_of(view.argv.begin(), view.argv.end(), [&](const auto& argument) {
                        return argument.find(key_path) != std::string::npos;
                    }),
                "key file credential or path leaked into startup provenance");
    }

    fs::remove(key);
    require(serve({"ninfer-serve", "--config", cfg.string(), "--api-key", "explicit"}).api_key ==
                "explicit",
            "CLI key did not replace a lower-layer key file before file I/O");
    require(rejection([&] { serve({"ninfer-serve", "--config", cfg.string()}); })
                    .find("not readable") != std::string::npos,
            "missing key file did not refuse startup");
    const auto inline_cfg =
        files.write("model.path = 'model.ninfer'\nserver.api_key = 'lower-layer'\n");
    files.write("private-value", "credential-file");
    require(serve({"ninfer-serve", "--config", inline_cfg.string(), "--api-key-file", key_path})
                    .api_key == "private-value",
            "CLI key file did not replace a lower-layer inline key");
    for (const auto& message : {
             rejection([&] {
                 serve({"ninfer-serve", "model.ninfer", "--api-key-file", key_path,
                        "--api-key", "inline"});
             }),
             rejection([&] {
                 serve({"ninfer-serve", "model.ninfer", "--api-key-file", key_path,
                        "--api-key-file", key_path});
             }),
             rejection([&] {
                 const auto both = files.write("model.path = 'model.ninfer'\n"
                                               "server.api_key_file = 'credential-file'\n"
                                               "server.api_key = 'inline'\n");
                 serve({"ninfer-serve", "--config", both.string()});
             })}) {
        require(message.find("specify only one") != std::string::npos,
                "one configuration layer accepted competing authentication sources");
    }
    for (const auto& content : {std::string{}, std::string("one\ntwo\n"), std::string("key\0", 4),
                                std::string(4097, 'x')}) {
        files.write(content, "credential-file");
        require(rejection([&] {
                    serve({"ninfer-serve", "model.ninfer", "--api-key-file", key_path});
                }).find("server.api_key_file") != std::string::npos,
                "invalid key file failed without identifying the source");
    }
}

void test_serve_product_launch(const Files& files) {
    const auto config = files.write(R"(
model.path = 'model.ninfer'
model.vision = true
engine.context_capacity = 'auto'
engine.max_context = 131072
engine.max_concurrency = 2
engine.pending_timeout = '180s'
engine.gpu_keep_warm = '60s'
context_cache.host_capacity = '20867.734375MiB'
speculative.backend = 'dflash2'
speculative.draft_tokens = 7
speculative.proposal_head = 'optimized'
generation.preserve_thinking = true
server.deployment_profile = 'qwen4-5090'
server.stop_event = 'Global\NInfer-Serve-Stop-0123456789abcdef0123456789abcdef'
)");
    const std::string binary(64, 'a');
    const std::string artifact(64, 'b');
    const std::string configuration(64, 'c');
    const auto start = [&](std::vector<std::string> flags) {
        std::vector<std::string> args{"ninfer-serve", "--config", config.string()};
        args.insert(args.end(), flags.begin(), flags.end());
        return serve(std::move(args));
    };
    const auto options = start({"--host", "0.0.0.0", "--port", "18888", "--model-id", "q4-ninfer",
                                "--binary-sha256", binary, "--artifact-sha256", artifact,
                                "--config-sha256", configuration, "--gpu-keep-warm-ms", "30000"});
    const auto& e = options.launch.engine;
    require(e.context_capacity.mode == ninfer::ContextCapacityMode::Automatic &&
                e.max_context == 131072 && e.max_concurrency == 2 && e.pending_timeout_ms == 180000 &&
                e.gpu_keep_warm_ms == 30000 && e.context_cache.host_capacity_bytes == 21881405440ULL &&
                e.enable_vision && e.speculative.backend == ninfer::SpeculativeBackend::DFlash2 &&
                e.speculative.draft_tokens == 7 &&
                e.speculative.proposal_head == ninfer::ProposalHead::Optimized &&
                options.launch.generation.preserve_thinking == true,
            "Qwen4 profile did not resolve to the requested engine settings");
    require(options.host == "0.0.0.0" && options.port == 18888 &&
                options.model_id_override == "q4-ninfer" && options.deployment_profile == "qwen4-5090" &&
                options.binary_sha256 == binary && options.artifact_sha256 == artifact &&
                options.config_sha256 == configuration && options.stop_event.starts_with("Global\\"),
            "Qwen4 profile lost listener, lifecycle or deployment identity settings");
    require(start({}).launch.engine.gpu_keep_warm_ms == 60000 &&
                start({"--gpu-keep-warm-ms", "0"}).launch.engine.gpu_keep_warm_ms == 0,
            "file keep-warm duration or explicit CLI disable was lost");
    for (const auto& [flag, value, reason] :
         {std::tuple{"--binary-sha256", std::string(64, 'A'), "lowercase SHA-256"},
          std::tuple{"--artifact-sha256", std::string(63, 'a'), "lowercase SHA-256"},
          std::tuple{"--config-sha256", std::string(64, 'g'), "lowercase SHA-256"},
          std::tuple{"--deployment-profile", std::string("bad/name"), "deployment profile"},
          std::tuple{"--stop-event", std::string("Local\\NInfer-Serve-Stop-00"), "32 lowercase hex"},
          std::tuple{"--gpu-keep-warm-ms", std::string("4294967296"), "expected an integer"}}) {
        require(rejection([&] { start({flag, value}); }).find(reason) != std::string::npos,
                "invalid product value did not receive a field-level diagnostic");
    }
}

void test_serve_durability(const Files& files) {
    struct Setting {
        const char* flag;
        const char* cli_value;
        const char* key;
        const char* toml_value;
    };
    constexpr Setting phase_b[] = {
        {"--session-checkpoint-dir", "state", "server.checkpoints.directory", "'state'"},
        {"--session-checkpoint-quota-mib", "24576", "server.checkpoints.quota", "'24GiB'"},
        {"--session-checkpoint-staging-mib", "256", "server.checkpoints.staging_capacity", "268435456"},
        {"--session-checkpoint-write-buffer-mib", "6144", "server.checkpoints.write_buffer_capacity",
         "'6GiB'"},
        {"--session-checkpoint-min-tokens", "0", "server.checkpoints.min_tokens", "0"},
        {"--session-checkpoint-autosave=false", nullptr, "server.checkpoints.autosave", "false"},
        {"--session-checkpoint-require-origin-auth", nullptr,
         "server.checkpoints.require_origin_auth", "true"},
        {"--no-session-checkpoint-pressure-save", nullptr, "server.checkpoints.pressure_save", "false"},
        {"--shutdown-report", "stop.json", "server.shutdown_report", "'stop.json'"},
    };
    const std::string key(32, 'k'), sha(64, 'a');
    const std::vector<std::string> prerequisites{"ninfer-serve", "model.ninfer", "--api-key", key,
        "--binary-sha256", sha, "--artifact-sha256", sha, "--config-sha256", sha,
        "--host-cache-capacity", "1GiB"};
    auto args = prerequisites;
    std::string toml;
    for (const auto& setting : phase_b) {
        args.emplace_back(setting.flag);
        if (setting.cli_value) args.emplace_back(setting.cli_value);
        toml += std::string(setting.key) + " = " + setting.toml_value + "\n";
    }
    auto from_file = prerequisites;
    from_file.insert(from_file.end(), {"--config", files.write(toml).string()});
    for (const auto& settings : {args, from_file}) {
        const auto o = serve(settings);
        require(o.checkpoint_directory.filename() == "state" && o.checkpoint_quota == 24ULL << 30 &&
            o.checkpoint_staging_capacity == 256ULL << 20 && o.checkpoint_write_buffer_capacity == 6ULL << 30 &&
            o.checkpoint_min_tokens == 0 && !o.checkpoint_autosave && o.checkpoint_require_origin_auth &&
            !o.checkpoint_pressure_save && o.shutdown_report.filename() == "stop.json", "checkpoint options lost");
    }
    for (const auto& settings : {
            std::vector<std::string>{"--session-checkpoint-autosave", "--session-checkpoint-pressure-save",
                "--no-session-checkpoint-require-origin-auth"},
            std::vector<std::string>{"--config", files.write("server.checkpoints.autosave = true\n"
                "server.checkpoints.pressure_save = true\nserver.checkpoints.require_origin_auth = false\n").string()}}) {
        auto alternate = prerequisites;
        alternate.insert(alternate.end(), settings.begin(), settings.end());
        const auto o = serve(alternate);
        require(o.checkpoint_autosave && o.checkpoint_pressure_save && !o.checkpoint_require_origin_auth,
                "alternative checkpoint boolean assignments lost");
    }
    require(!serve({"ninfer-serve", "model.ninfer", "--no-session-checkpoint-autosave"}).checkpoint_autosave,
            "negated autosave assignment lost");
    for (const auto& flag : {"--api-key", "--binary-sha256", "--config-sha256", "--artifact-sha256"}) {
        auto missing = args;
        auto it = std::find(missing.begin(), missing.end(), flag);
        missing.erase(it, it+2);
        require(rejection([&]{ serve(missing); }).find("server.checkpoints.directory") != std::string::npos,
                "configured directory accepted missing prerequisite");
    }
    auto disabled = args;
    disabled.emplace_back("--no-prefix-reuse");
    require(rejection([&]{ serve(disabled); }).find("Host backing") != std::string::npos, "cache disabled");
    auto zero = args;
    *std::next(std::find(zero.begin(), zero.end(), "--host-cache-capacity")) = "0B";
    require(rejection([&]{ serve(zero); }).find("Host backing") != std::string::npos, "zero Host budget");
    auto short_key = args;
    *std::next(std::find(short_key.begin(), short_key.end(), "--api-key")) = std::string(31, 'k');
    require(rejection([&]{ serve(short_key); }).find("32 API key bytes") != std::string::npos, "short strict key");
    auto no_root = prerequisites;
    no_root.emplace_back("--session-checkpoint-require-origin-auth");
    require(rejection([&]{ serve(no_root); }).find("requires a checkpoint directory") != std::string::npos,
            "strict origin accepted without root");
    require(rejection([] {
                serve({"ninfer-serve", "--session-checkpoint-quota-mib", "0"});
            }).find("expected an integer") != std::string::npos,
            "zero quota accepted");
}

void test_file_merge(const Files& files) {
    const auto path = files.write(R"(
[model]
path = "weights/model.ninfer"
vision = true
[vision]
memory_budget = "512MiB"
[engine]
max_context = 16384
linear_state_dtype = "bf16"
context_capacity = "1.5GiB"
prefill_chunk = 4096
cuda_graph = true
[context_cache]
host_capacity = "0.0625MiB"
[speculative]
backend = "mtp"
draft_tokens = 3
proposal_head = "optimized"
length_policy = "adaptive"
[generation]
thinking = true
[generation.sampling]
temperature = 0.8
seed = "18446744073709551615"
[cli]
prompt = "file prompt"
reasoning_effort = "high"
stop_token_ids = [42]
stop = ["END"]
[cli.constraint]
kind = "regex"
regex = "file"
)");
    const auto base = parse({"ninfer", "--config", path.string()});
    require(base.launch.engine.artifact_path == files.root / "weights/model.ninfer",
            "file-relative model path changed");
    require(base.launch.engine.context_capacity.explicit_bytes == (1536ULL << 20) &&
                base.launch.engine.linear_state_dtype == ninfer::LinearStateDType::BFloat16 &&
                base.launch.engine.context_cache.host_capacity_bytes == 65536 &&
                base.launch.engine.vision_memory_budget_bytes == (512ULL << 20),
            "file values or exact capacity conversion failed");
    require(base.launch.engine.speculative.length_policy ==
                ninfer::SpeculativeLengthPolicy::Adaptive,
            "file length policy was ignored");
    const auto reset =
        parse({"ninfer", "--config", path.string(), "--spec-length-policy", "default"});
    require(reset.launch.engine.speculative.length_policy == ninfer::SpeculativeLengthPolicy::Fixed,
            "explicit policy reset retained the file value");
    require(base.launch.generation.sampling.seed == UINT64_MAX,
            "uint64 seed string lost precision");
    const auto replaced = parse({"ninfer",
                                 "--max-context=32768",
                                 "--linear-state-dtype",
                                 "fp32",
                                 "--config",
                                 path.string(),
                                 "--messages",
                                 "local.json",
                                 "--no-vision",
                                 "--vision-memory-budget",
                                 "768MiB",
                                 "--spec",
                                 "none",
                                 "--temperature",
                                 "model",
                                 "--seed",
                                 "default",
                                 "--no-thinking",
                                 "--context-capacity",
                                 "auto",
                                 "--host-cache-capacity",
                                 "default",
                                 "--choice",
                                 "",
                                 "--clear-stops",
                                 "--reasoning-stop",
                                 "FIN"});
    require(replaced.launch.engine.max_context == 32768 &&
                replaced.launch.engine.linear_state_dtype == ninfer::LinearStateDType::Float32 &&
                replaced.launch.engine.context_capacity.mode ==
                    ninfer::ContextCapacityMode::Automatic &&
                !replaced.launch.engine.enable_vision &&
                replaced.launch.engine.vision_memory_budget_bytes == (768ULL << 20),
            "command-line overrides were applied before the file");
    require(replaced.prompt.empty() && replaced.messages_path == fs::absolute("local.json"),
            "input choice or argv path base failed");
    require(replaced.launch.engine.speculative.backend == ninfer::SpeculativeBackend::None &&
                replaced.launch.engine.speculative.draft_tokens == 0 &&
                replaced.launch.engine.speculative.proposal_head == ninfer::ProposalHead::Full &&
                replaced.launch.engine.speculative.length_policy ==
                    ninfer::SpeculativeLengthPolicy::Fixed,
            "disabled backend retained dependent settings");
    require(!replaced.launch.generation.sampling.temperature &&
                replaced.launch.generation.sampling.seed == 0 &&
                replaced.launch.engine.context_cache.host_capacity_bytes == 0,
            "explicit reset inherited lower-priority values");
    require(replaced.launch.generation.enable_thinking == false && !replaced.reasoning_effort,
            "higher-priority thinking did not replace the effort");
    require(replaced.constraint.kind == ConstraintKind::Choice &&
                replaced.constraint.choices == std::vector<std::string>{""},
            "constraint selection did not replace the whole group");
    require(replaced.stop_token_ids.empty() && replaced.stop_strings.size() == 1 &&
                replaced.stop_strings[0].text == "FIN" &&
                replaced.stop_strings[0].channel == ninfer::OutputChannel::Reasoning,
            "clear-stops did not reset all three lists");
    const auto lists = parse({"ninfer", "--config", path.string(), "--stop", "A", "--stop", "B",
                              "--constraint", "none"});
    require(lists.stop_token_ids == std::vector<ninfer::TokenId>{42} &&
                lists.stop_strings.size() == 2 && lists.stop_strings.front().text == "A" &&
                lists.constraint.kind == ConstraintKind::None,
            "first list occurrence did not replace only its inherited list");
    const auto rendered =
        ninfer::product::format_configuration(ninfer::product::configuration_view(replaced));
    require(rendered.find("[argv:") != std::string::npos &&
                rendered.find("[file:") != std::string::npos,
            "configuration display lost provenance");
}

void test_file_errors_and_example(const Files& files) {
    for (const auto* extra :
         {"[unknown]\n", "[engine]\ndevice = '0'\n", "[engine]\nmax_context = 1.5\n",
          "[model]\nvision = 'false'\n", "[engine]\ndevice = -1\n",
          "[generation.sampling]\ntemperature = inf\n", "[engine]\ndevice = 0\ndevice = 1\n",
          "[engine]\ncontext_capacity = 0\n", "[speculative]\nbackend = 'mtp'\n"}) {
        const auto path =
            files.write(std::string("model.path = 'model.ninfer'\ncli.prompt = 'x'\n") + extra);
        const auto message = rejection([&] { parse({"ninfer", "--config", path.string()}); });
        require(message.find(path.string() + ":") != std::string::npos,
                "file diagnostic lost source location");
    }
    const auto inactive = files.write("model.path = 'model.ninfer'\ncli.prompt = 'x'\ncli.messages "
                                      "= 'missing.json'\ncli.constraint.kind = 'grammar'\n");
    require(serve({"ninfer-serve", "--config", inactive.string()}).launch.engine.max_context ==
                8192,
            "inactive CLI paths were opened or required");
    const auto example = fs::path(NINFER_SOURCE_DIR) / "ninfer.example.toml";
    const auto cli     = parse({"ninfer", "--config", example.string()});
    const auto server  = serve({"ninfer-serve", "--config", example.string()});
    require(cli.launch.engine.artifact_path ==
                fs::path(NINFER_SOURCE_DIR) / "out/qwen3_8_flash_next.ninfer",
            "root example path is not relative to its file");
    require(
        cli.launch.generation.max_tokens == 128 && server.launch.generation.max_tokens == 8192 &&
            cli.launch.engine.linear_state_dtype == ninfer::LinearStateDType::Float32 &&
            server.launch.engine.linear_state_dtype == ninfer::LinearStateDType::Float32 &&
            !cli.launch.engine.context_cache.enabled && server.launch.engine.context_cache.enabled,
        "shared example did not select entry-specific defaults");
}

void test_deployment(const Files& files) {
    const std::string source = R"(
model.path = 'model.ninfer'
cli.prompt = 'hello'
[distributed]
coordinator_node = 10
control_host = '192.168.100.51'
connect_timeout = '15s'
shutdown_timeout = '2s'
[distributed.parallel]
tp = 2
ep = 2
[[distributed.nodes]]
id = 10
worker = '/home/neroued/ninfer/build/apps/ninfer-worker'
artifact = '/home/neroued/ninfer/out/model.ninfer'
[[distributed.nodes]]
id = 20
ssh = 'neroued@192.168.100.50'
worker = '/home/neroued/ninfer/build/apps/ninfer-worker'
artifact = '/home/neroued/ninfer/out/model.ninfer'
[distributed.nodes.environment]
NCCL_SOCKET_IFNAME = '=enp1s0f0np0'
[[distributed.ranks]]
rank = 0
node = 10
device = 0
[[distributed.ranks]]
rank = 1
node = 20
device = 0
)";
    const auto path          = files.write(source);
    const auto cli           = parse({"ninfer", "--config", path.string()});
    const auto server        = serve({"ninfer-serve", "--config", path.string()});
    require(cli.launch.engine.deployment && server.launch.engine.deployment,
            "entry lost deployment configuration");
    const auto& d = *cli.launch.engine.deployment;
    require(d.coordinator_node == 10 && d.parallel.tp == 2 && d.parallel.ep == 2 &&
                d.parallel.dp == 1 && d.parallel.adp == 1 && d.ranks.size() == 2 &&
                d.connect_timeout_ms == 15000 && d.shutdown_timeout_ms == 2000 &&
                d.control_port == 0 &&
                d.nodes[1].environment.at("NCCL_SOCKET_IFNAME") == "=enp1s0f0np0",
            "deployment values differ");
    const auto printed =
        ninfer::product::format_configuration(ninfer::product::configuration_view(cli));
    require(printed.find("nodes[1].ssh") != std::string::npos &&
                printed.find("192.168.100.50") != std::string::npos &&
                printed.find("parallel.adp") != std::string::npos,
            "deployment is missing from startup display");
    auto adp_source                        = source;
    constexpr std::string_view adp_setting = "adp = 2\n";
    adp_source.insert(adp_source.find("[[distributed.nodes]]"), adp_setting);
    const auto adp_path   = files.write(adp_source);
    const auto adp_cli    = parse({"ninfer", "--config", adp_path.string()});
    const auto adp_server = serve({"ninfer-serve", "--config", adp_path.string()});
    require(adp_cli.launch.engine.deployment->parallel.adp == 2 &&
                adp_server.launch.engine.deployment->parallel.adp == 2 &&
                adp_cli.launch.engine.deployment->parallel.dp == 1,
            "attention DP was not preserved independently of full-model replicas");
    adp_source.replace(adp_source.find(adp_setting), adp_setting.size(), "adp = 0\n");
    const auto invalid_adp = files.write(adp_source);
    const auto adp_error = rejection([&] { parse({"ninfer", "--config", invalid_adp.string()}); });
    require(adp_error.find(invalid_adp.string() + ":") != std::string::npos,
            "attention DP diagnostic lost its source location");
    for (const auto& [before, after] :
         std::vector<std::pair<std::string, std::string>>{{"rank = 1", "rank = 0"},
                                                          {"node = 20", "node = 99"},
                                                          {"tp = 2", "tp = 0"},
                                                          {"connect_timeout", "connect_timout"},
                                                          {"worker = '/", "worker = '"}}) {
        auto invalid = source;
        invalid.replace(invalid.find(before), before.size(), after);
        const auto file  = files.write(invalid);
        const auto error = rejection([&] { parse({"ninfer", "--config", file.string()}); });
        require(error.find(file.string() + ":") != std::string::npos,
                "deployment diagnostic lost its source location");
    }
}

void test_context_display() {
    ninfer::EngineDescription description;
    description.ranks.resize(2);
    description.max_context                     = 262144;
    description.context_token_capacity_estimate = 1048576;
    description.context_pools = {{0, ninfer::ContextMemoryDomain::Device, 8ULL << 30, 1ULL << 20},
                                 {1, ninfer::ContextMemoryDomain::Device, 6ULL << 30, 1ULL << 20},
                                 {0, ninfer::ContextMemoryDomain::Host, 1ULL << 30, 1ULL << 20}};
    const auto text           = ninfer::product::format_context_capacity(description);
    require(text.find("across 2 ranks") != std::string::npos &&
                text.find("host ") != std::string::npos &&
                text.find("KV ~1,048,576 tokens") != std::string::npos &&
                text.find("~4.0 x 262144-token contexts") != std::string::npos &&
                text.find('\n') == std::string::npos,
            "Context display lost the shared estimate or expanded beyond one line");
}

void test_swa_and_dspark_options(const Files& files) {
    const auto def = parse({"ninfer", "m.ninfer", "--prompt", "hi"});
    require(def.launch.engine.swa_kv_cache == ninfer::KvCacheStorage::BFloat16,
            "default swa_kv_dtype must be bf16");
    const auto fp8 = parse({"ninfer", "m.ninfer", "--prompt", "hi", "--swa-kv-dtype", "fp8",
                            "--spec", "dspark"});
    require(fp8.launch.engine.swa_kv_cache == ninfer::KvCacheStorage::Fp8E4m3fnGroup128Ue8m0 &&
                fp8.launch.engine.speculative.backend == ninfer::SpeculativeBackend::DSpark &&
                fp8.launch.engine.speculative.draft_tokens == 7,
            "swa-kv-dtype fp8 and dspark default draft_tokens=7 failed");
    const auto custom = parse({"ninfer", "m.ninfer", "--prompt", "hi", "--spec", "dspark",
                               "--draft-tokens", "4"});
    require(custom.launch.engine.speculative.draft_tokens == 4,
            "dspark explicit draft_tokens failed");
    const auto toml = files.write(
        "model.path = 'm.ninfer'\ncli.prompt = 'hi'\n"
        "[engine]\nswa_kv_dtype = 'fp8'\n[speculative]\nbackend = 'dspark'\ndraft_tokens = 5\n");
    const auto from_file = parse({"ninfer", "--config", toml.string()});
    require(from_file.launch.engine.swa_kv_cache == ninfer::KvCacheStorage::Fp8E4m3fnGroup128Ue8m0 &&
                from_file.launch.engine.speculative.backend == ninfer::SpeculativeBackend::DSpark &&
                from_file.launch.engine.speculative.draft_tokens == 5,
            "TOML swa_kv_dtype / dspark failed");
    (void)rejection([&] {
        parse({"ninfer", "m.ninfer", "--prompt", "hi", "--swa-kv-dtype", "nvfp4"});
    });
    (void)rejection([&] {
        parse({"ninfer", "m.ninfer", "--prompt", "hi", "--spec", "dspark", "--draft-tokens", "8"});
    });
    (void)rejection([&] {
        parse({"ninfer", "m.ninfer", "--prompt", "hi", "--spec", "dspark", "--draft-tokens", "0"});
    });
}

} // namespace

int main() {
    try {
        Files files;
        test_arguments();
        test_ple_placement(files);
        test_speculative_length_policy(files);
        test_speculative_cost_table_options(files);
        test_memory_headroom(files);
        test_serve_api_key_file(files);
        test_serve_product_launch(files);
        test_serve_durability(files);
        test_file_merge(files);
        test_file_errors_and_example(files);
        test_deployment(files);
        test_context_display();
        test_swa_and_dspark_options(files);
        std::cout << "ok\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
