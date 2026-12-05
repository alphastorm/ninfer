#include "tool_decoder_test_support.h"
#include "models/common/frontend/digest.h"
#include "models/common/qwen/frontend/tool_contract.h"
#include "models/common/qwen/frontend/tool_grammar.h"
#include "models/common/qwen/frontend/tool_call_parser.h"
#include "text/grammar.h"

#include <nlohmann/json.hpp>

#include <array>
#include <iostream>
#include <optional>
#include <stdexcept>

namespace {
using tool_decoder_test::completed;
using tool_decoder_test::feed;
using tool_decoder_test::finish;
namespace frontend = ninfer::models::qwen::frontend;
using Json         = nlohmann::ordered_json;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

ninfer::text::GrammarCompiler compiler() {
    std::vector<std::string> tokens;
    for (int i = 0; i < 256; ++i) tokens.emplace_back(1, static_cast<char>(i));
    tokens.emplace_back();
    return {std::move(tokens), {256}, 32 * 1024 * 1024};
}

auto contract(const Json& schema, bool strict, ninfer::ToolChoice choice = {}) {
    std::vector<std::string> definitions{
        Json{{"type", "function"},
             {"function", {{"name", "call"}, {"parameters", schema}, {"strict", strict}}}}
            .dump()};
    return frontend::select_tool_call_contract(
        frontend::build_tool_call_output_contract(definitions), choice);
}

bool accepts(ninfer::text::GrammarCompiler& compiler,
             const frontend::ToolCallOutputContract& contract, std::string_view value,
             const std::optional<ninfer::OutputConstraint>& body = std::nullopt,
             frontend::ChatProtocol protocol                     = frontend::ChatProtocol::Legacy,
             std::string_view close                              = {}) {
    auto matcher = frontend::compile_tool_grammar(compiler, contract, close, {}, body, protocol);
    std::vector<std::uint32_t> words(matcher->mask_words());
    for (unsigned char c : value) {
        if (matcher->masks({}, words) || !(words[c / 32] & (1u << (c % 32)))) return false;
        matcher->accept(c);
        matcher->confirm();
    }
    return matcher->masks({}, words) == 0 && (words[256 / 32] & 1u);
}

std::string call(std::string_view value, std::string_view name = "call") {
    return "<tool_call>\n<function=" + std::string(name) + ">\n<parameter=x>\n" +
           std::string(value) + "\n</parameter>\n</function>\n</tool_call>";
}

Json schema(const Json& value) {
    return {{"type", "object"},
            {"properties", {{"x", value}}},
            {"required", {"x"}},
            {"additionalProperties", false}};
}

void basic_contracts(ninfer::text::GrammarCompiler& compiled) {
    const Json source{
        {"type", "object"},
        {"properties", {{"a", {{"type", "string"}}}, {"b", {{"type", "integer"}, {"minimum", 5}}}}},
        {"required", {"a", "b"}},
        {"additionalProperties", true}};
    const auto basic = contract(source, false);
    require(basic->constrained, "ordinary tools did not enable basic constraints");
    const std::string reordered =
        "<tool_call>\n<function=call>\n<parameter=b>\n1\n</parameter>\n"
        "<parameter=a>\n007\n</parameter>\n<parameter=extra-key.键>\ntrue\n</parameter>\n"
        "</function>\n</tool_call>";
    require(accepts(compiled, *basic, reordered),
            "basic closed or reordered an open parameter list");
    frontend::ToolCallOutputDecoder decoded(basic, 64);
    (void)feed(decoded, reordered);
    const auto arguments = Json::parse(finish(decoded).tool_calls.at(0).arguments_json);
    require(arguments == Json{{"b", 1}, {"a", "007"}, {"extra-key.键", true}},
            "non-strict value normalization changed");
    require(accepts(compiled, *basic, "An ordinary answer."), "default auto forced a call");
    for (const Json& property : {Json{{"$ref", "#/$defs/text"}}, Json{{"enum", {"123", "456"}}}}) {
        auto source             = schema(property);
        source["$defs"]["text"] = {{"type", "string"}};
        const auto bound        = contract(source, false);
        require(accepts(compiled, *bound, call("123")), "basic type hint rejected raw string");
        frontend::ToolCallOutputDecoder decoder(bound, 64);
        (void)feed(decoder, call("123"));
        require(Json::parse(finish(decoder).tool_calls.at(0).arguments_json)["x"] == "123",
                "basic reference or enum lost its string encoding");
    }
    require(
        !accepts(compiled, *basic, "<tool_call>\n<function=missing>\n</function>\n</tool_call>"),
        "default auto admitted an undeclared function");

    for (const Json& complex :
         {Json{{"anyOf", {{{"type", "object"}}, {{"type", "object"}, {"required", {"x"}}}}}},
          Json{{"$ref", "https://example.test/schema"}},
          Json{{"type", "object"}, {"patternProperties", {{".*", {{"type", "string"}}}}}},
          schema({{"type", {"string", "null"}}, {"format", "uri"}})}) {
        const auto bound = contract(complex, false);
        require(accepts(compiled, *bound, call("hello")),
                "non-strict schema reached strict validation or closed the parameter list");
    }

    const auto integer         = contract(schema({{"type", "integer"}}), false);
    const std::string repeated = "<tool_call>\n<function=call>\n<parameter=x>\n1\n</parameter>\n"
                                 "<parameter=x>\n2\n</parameter>\n</function>\n</tool_call>";
    require(!accepts(compiled, *integer, repeated),
            "basic sampling admitted a duplicate parameter");

    // Known names cannot escape through the open-name branch or another cached codec layout.
    const auto string = contract(schema({{"type", "string"}}), false);
    for (const auto& bound : {integer, string}) {
        require(accepts(compiled, *bound, call("7")),
                "shared basic grammar changed with value types");
        frontend::ToolCallOutputDecoder decoder(bound, 64);
        (void)feed(decoder, call("7"));
        const auto args = Json::parse(finish(decoder).tool_calls.at(0).arguments_json);
        require(args["x"] == (bound == string ? Json("7") : Json(7)),
                "compiled grammar leaked another request's argument types");
    }
    require(accepts(compiled, *string, call("text")) &&
                accepts(compiled, *integer, call("text")) &&
                accepts(compiled, *integer, call("\"text\"")) &&
                accepts(compiled, *integer, call("{\"a\":1,}")),
            "basic envelope applied strict JSON assertions");
    for (const auto value : {"1e999", R"("\uD800")", R"("\uD800\uDC00")",
                             R"({"nested":[true,null,1]})"}) {
        require(accepts(compiled, *integer, call(value)), "basic envelope rejected mismatch");
        frontend::ToolCallOutputDecoder decoder(integer, 64);
        const auto visible = feed(decoder, call(value));
        const auto result = finish(decoder);
        require(result.tool_calls.empty() && visible + result.content == call(value),
                "basic type mismatch did not preserve raw text");
    }

    const auto two = reordered + "\n" + call("2");
    for (std::size_t cut = 0; cut < two.size(); ++cut) {
        frontend::ToolCallOutputDecoder decoder(basic, 64);
        (void)feed(decoder, std::string_view(two).substr(0, cut));
        const auto result = finish(decoder, ninfer::FinishReason::OutputLimit);
        require(completed(result.tool_calls) == (cut >= reordered.size() ? 1 : 0),
                "non-strict truncation lost a completed call");
    }
    ninfer::ToolChoice automatic;
    automatic.constraints = ninfer::ToolConstraintMode::Automatic;
    require(!contract(source, false, automatic)->constrained,
            "explicit auto ignored the free route");
    automatic.mode = ninfer::ToolChoiceMode::Required;
    require(contract(source, false, automatic)->constrained, "auto relaxed a required choice");
    require(contract(schema({{"type", "integer"}}), true, automatic)->constrained,
            "auto relaxed strict arguments");
}

void parameter_names(ninfer::text::GrammarCompiler& compiled) {
    const auto bound = contract({{"type", "object"},
                                 {"properties",
                                  {{"n", {{"type", "integer"}}},
                                   {"name", {{"type", "integer"}}},
                                   {"names", {{"type", "string"}}},
                                   {"键", {{"type", "integer"}}}}}},
                                false);
    const auto wire  = [](std::string_view name, std::string_view value) {
        return "<tool_call>\n<function=call>\n<parameter=" + std::string(name) + ">\n" +
               std::string(value) + "\n</parameter>\n</function>\n</tool_call>";
    };
    for (const auto* name : {"n", "name", "键"}) {
        require(accepts(compiled, *bound, wire(name, "1")), "known JSON name rejected");
        require(accepts(compiled, *bound, wire(name, "raw")), "known name rejected fallback input");
    }
    for (const auto* name : {"na", "names", "named", "键名"})
        require(accepts(compiled, *bound, wire(name, "raw")), "open name prefix rejected");
    for (const auto* name : {"", "<other", "a>b", "a\nb", "a\rb"})
        require(!accepts(compiled, *bound, wire(name, "raw")),
                "invalid Qwen parameter name admitted");
}

void selected_contracts(ninfer::text::GrammarCompiler& compiled) {
    const auto parameters = schema({{"type", "integer"}, {"minimum", 2}, {"maximum", 3}});
    std::vector<std::string> definitions;
    for (const char* name : {"strict", "loose", "excluded"}) {
        definitions.push_back(
            Json{{"type", "function"},
                 {"function",
                  {{"name", name},
                   {"parameters",
                    std::string_view(name) == "excluded" ? Json{{"type", "object"}} : parameters},
                   {"strict", std::string_view(name) != "loose"}}}}
                .dump());
    }
    const auto declarations = frontend::build_tool_call_output_contract(definitions);
    ninfer::ToolChoice choice;
    choice.constraints   = ninfer::ToolConstraintMode::Automatic;
    choice.allowed_names = std::vector<std::string>{"strict", "loose"};
    const auto selected  = frontend::select_tool_call_contract(declarations, choice);
    require(accepts(compiled, *selected, "ordinary answer"), "selection forced an auto call");
    require(!accepts(compiled, *selected, call("wrong", "strict")),
            "non-strict sibling relaxed strict values");
    require(!accepts(compiled, *selected, call("2", "excluded")),
            "selection admitted an excluded function");
    const auto mixed = call("2", "strict") + "\n" + call("8", "loose");
    require(accepts(compiled, *selected, mixed), "mixed strict/non-strict calls rejected");
    frontend::ToolCallOutputDecoder decoder(selected, 64);
    (void)feed(decoder, mixed);
    const auto calls = finish(decoder).tool_calls;
    require(calls.size() == 2 && Json::parse(calls[0].arguments_json)["x"] == 2 &&
                Json::parse(calls[1].arguments_json)["x"] == 8,
            "selected tools used another function's argument codec");

    choice.allowed_names = std::vector<std::string>{"loose"};
    choice.mode          = ninfer::ToolChoiceMode::Required;
    choice.parallel      = false;
    const auto single    = frontend::select_tool_call_contract(declarations, choice);
    require(accepts(compiled, *single, call("\"wrong\"", "loose")) &&
                !accepts(compiled, *single, call("2", "strict")) &&
                !accepts(compiled, *single, "ordinary answer"),
            "reselecting declarations lost the required function policy");
    for (const auto& names : {std::vector<std::string>{}, std::vector<std::string>{"missing"}}) {
        choice.allowed_names = names;
        bool rejected        = false;
        try {
            (void)frontend::select_tool_call_contract(declarations, choice);
        } catch (const ninfer::RequestError&) { rejected = true; }
        require(rejected, "required selection accepted an empty or unknown function set");
    }
}

void json_body_contracts(ninfer::text::GrammarCompiler& compiled) {
    const auto parameters    = schema({{"type", "integer"}, {"minimum", 2}, {"maximum", 3}});
    const auto automatic     = contract(parameters, true);
    const auto body          = ninfer::OutputConstraint::json_schema(R"({"type":"object",
        "properties":{"status":{"const":"ok"}},"required":["status"],
        "additionalProperties":false})");
    const std::string answer = " \n{ \"status\" : \"ok\" }\t";
    require(accepts(compiled, *automatic, answer, body) &&
                !accepts(compiled, *automatic, "{\"status\":\"bad\"}", body),
            "tool composition changed formatted JSON body constraints");
    require(accepts(compiled, *automatic, call("2"), body) &&
                !accepts(compiled, *automatic, call("4"), body),
            "JSON body whitespace changed strict tool parameters");
    ninfer::ToolChoice choice;
    choice.mode         = ninfer::ToolChoiceMode::Required;
    const auto required = contract(parameters, true, choice);
    require(!accepts(compiled, *required, answer, body) &&
                accepts(compiled, *required, call("2"), body),
            "JSON body whitespace bypassed required tool choice");
}

void name_transactions() {
    const auto bound       = contract(schema({{"type", "string"}}), false);
    const std::string head = "<tool_call>\n<function=call>\n";
    const std::string tail = "</function>\n</tool_call>";
    const auto parameter   = [](std::string_view name, std::string_view value = "v") {
        return "<parameter=" + std::string(name) + ">\n" + std::string(value) + "\n</parameter>\n";
    };
    std::vector<std::string> vocab;
    for (int i = 0; i < 256; ++i) vocab.emplace_back(1, static_cast<char>(i));
    const int eos = 256;
    vocab.emplace_back();
    const std::vector<std::string> extra{parameter("x"),
                                         parameter("x2"),
                                         parameter("键"),
                                         parameter("new") + parameter("new"),
                                         "\n</parameter>\n" + parameter("x"),
                                         "\n</parameter>\n" + parameter("x2"),
                                         tail + "\n" + head + parameter("x"),
                                         "x>",
                                         "x2>",
                                         "键>",
                                         ">",
                                         "2>",
                                         head + parameter("x") + parameter("x"),
                                         head + parameter("x") + parameter("键")};
    vocab.insert(vocab.end(), extra.begin(), extra.end());
    ninfer::text::GrammarCompiler compiler(vocab, {eos}, 32 * 1024 * 1024);
    const auto token = [&](std::string_view bytes) {
        const auto it = std::find(vocab.begin(), vocab.end(), bytes);
        require(it != vocab.end(), "test token missing");
        return static_cast<int>(it - vocab.begin());
    };
    const auto allows = [](std::span<const std::uint32_t> words, int id) {
        return (words[id / 32] & (1u << (id % 32))) != 0;
    };
    const auto words = [](ninfer::text::GrammarSession& session) {
        std::vector<std::uint32_t> mask(session.mask_words());
        require(session.masks({}, mask) == 0, "unexpected constrained dead end");
        return mask;
    };
    const auto at = [&](std::string_view prefix) {
        return frontend::compile_tool_grammar(compiler, *bound, {}, prefix);
    };

    // Independent expected membership, including a complete duplicate entirely inside one token.
    struct Case {
        std::string prefix, candidate;
        bool accepted;
    };

    const std::vector<Case> cases{
        {head, parameter("x"), true},
        {head, parameter("new") + parameter("new"), false},
        {"", head + parameter("x") + parameter("x"), false},
        {"", head + parameter("x") + parameter("键"), true},
        {head + parameter("x"), parameter("x"), false},
        {head + parameter("x"), parameter("x2"), true},
        {head + parameter("键"), parameter("键"), false},
        {head + parameter("x"), tail + "\n" + head + parameter("x"), true},
        {head + parameter("x") + "<parameter=", "x>", false},
        {head + parameter("x") + "<parameter=", "x2>", true},
        {head + parameter("x") + "<parameter=x", ">", false},
        {head + parameter("x") + "<parameter=x", "2>", true},
        {head + "<parameter=x>\nvalue", "\n</parameter>\n" + parameter("x"), false},
        {head + "<parameter=x>\nvalue", "\n</parameter>\n" + parameter("x2"), true},
        {head + parameter("x", "<parameter=键>v</parameter><tool_call>"), parameter("键"), true},
    };
    for (const auto& test : cases) {
        auto session      = at(test.prefix);
        const auto before = words(*session);
        require(allows(before, token(test.candidate)) == test.accepted,
                "tool-name mask disagrees with independent expected membership");
        if (test.accepted) {
            session->accept(token(test.candidate));
            session->discard();
            require(words(*session) == before, "discard changed parameter-name state");
        }
    }

    auto session      = at(head + parameter("x"));
    const auto before = words(*session);
    const std::array drafts{token(parameter("x2")), token(parameter("x2")), token(parameter("键"))};
    std::vector<std::uint32_t> masks((drafts.size() + 1) * session->mask_words());
    require(session->masks(drafts, masks) == 0, "rejected duplicate draft failed a live request");
    auto reference      = at(head + parameter("x") + parameter("x2"));
    const auto expected = words(*reference);
    require(std::equal(expected.begin(), expected.end(), masks.begin() + session->mask_words()),
            "speculative position did not include accepted draft names");
    require(!allows(expected, drafts[1]) && words(*session) == before,
            "lookahead leaked tentative names");
    session->accept(drafts[0]);
    session->confirm();
    require(words(*session) == expected, "confirmed names differ from independently seeded state");

    // The same static compiled grammar must have independent request-local names.
    auto independent = at(head);
    require(allows(words(*independent), token(parameter("x"))), "names leaked across requests");
    std::unique_ptr<ninfer::text::GrammarSession> surviving;
    {
        ninfer::text::GrammarCompiler temporary(vocab, {eos}, 1);
        surviving = frontend::compile_tool_grammar(temporary, *bound, {}, head + parameter("x"));
    }
    require(!allows(words(*surviving), token(parameter("x"))) &&
                allows(words(*surviving), token(parameter("x2"))),
            "compiler destruction invalidated the tool vocabulary or name state");
    bool rejected = false;
    try {
        (void)at(head + parameter("x") + parameter("x"));
    } catch (const ninfer::RequestError&) { rejected = true; }
    require(rejected, "continuation seeded duplicate names");

    auto reasoning = frontend::compile_tool_grammar(compiler, *bound, "</think>",
                                                    head + parameter("x") + "</think>" + head);
    require(allows(words(*reasoning), token(parameter("x"))), "reasoning names leaked into tools");
    const auto body    = ninfer::OutputConstraint::json_schema(R"({"type":"string"})");
    const auto literal = Json(head + parameter("x") + parameter("x")).dump();
    auto json          = frontend::compile_tool_grammar(compiler, *bound, {}, literal, body);
    require(allows(words(*json), eos), "literal markup in JSON activated parameter uniqueness");
}

// Pin the entire admitted vocabulary, not only the target token. The same inputs also exercise
// cross-delimiter tokens and transactional draft lookahead before and after real eviction.
void product_mask_identity() {
    const std::string head = "<tool_call>\n<function=call>\n";
    const std::string parameter = "<parameter=input>\n";
    const std::string prefix = head + parameter;
    const std::string close = "\n</parameter>\n</function>\n</tool_call>";
    std::vector<std::string> vocab;
    for (int i = 0; i < 256; ++i) vocab.emplace_back(1, static_cast<char>(i));
    vocab.emplace_back(); // EOS
    for (const auto& token : {head, parameter, std::string("<parameter=other>\n"),
                              close, close + head, close + "\n" + head,
                              std::string("</think>{"), std::string("\"}\n")}) vocab.push_back(token);
    ninfer::text::GrammarCompiler compiled(vocab, {256}, 1);
    const std::vector<std::string> definitions{
        R"({"type":"function","function":{"name":"call","parameters":{}},"x-ninfer-tool-kind":"custom"})"};
    const auto custom = frontend::select_tool_call_contract(
        frontend::build_tool_call_output_contract(definitions), {});
    const auto body = ninfer::OutputConstraint::json_schema(
        R"({"type":"object","properties":{"x":{"const":"v"}},"required":["x"],"additionalProperties":false})");
    std::string differences;
    for (auto protocol : {frontend::ChatProtocol::Legacy, frontend::ChatProtocol::Qwen4}) {
        for (bool tool : {false, true}) {
            const auto framing = frontend::reasoning_close(protocol);
            const auto target = std::string("check") + std::string(framing) +
                (tool ? prefix + "opaque" + close +
                        (protocol == frontend::ChatProtocol::Legacy ? "\n" : "") + prefix + "1" + close
                      : "{\"x\":\"v\"}");
            std::vector<int32_t> ids;
            for (std::string_view rest(target); !rest.empty();) {
                std::size_t id = static_cast<unsigned char>(rest.front());
                for (std::size_t i = 257; i < vocab.size(); ++i)
                    if (vocab[i].size() > vocab[id].size() && rest.starts_with(vocab[i])) id = i;
                ids.push_back(static_cast<int32_t>(id));
                rest.remove_prefix(vocab[id].size());
            }
            ids.push_back(256);
            std::string first;
            for (unsigned pass = 0; pass < 2; ++pass) {
                auto matcher = frontend::compile_tool_grammar(compiled, *custom, framing, {}, body, protocol);
                require(matcher->observation().cache == ninfer::ConstraintCacheAccess::Built,
                        "mask comparison did not recompile");
                const auto words = matcher->mask_words();
                std::vector<std::uint32_t> masks(3 * words), restored(words);
                std::vector<std::uint8_t> serialized;
                for (std::size_t i = 0; i < ids.size(); ++i) {
                    const auto drafts = std::span(ids).subspan(i, std::min<std::size_t>(2, ids.size() - i));
                    const auto used = std::span(masks).first((drafts.size() + 1) * words);
                    (void)matcher->masks(drafts, used);
                    (void)matcher->masks({}, restored);
                    require(std::equal(restored.begin(), restored.end(), used.begin()) &&
                                (restored[ids[i] / 32] & (1u << (ids[i] % 32))),
                            "draft masks changed the committed language or rejected the product sequence");
                    if (tool && i && vocab[ids[i - 1]].ends_with(head)) {
                        constexpr unsigned other = 259; // <parameter=other>\n
                        require(!(restored[other / 32] & (1u << (other % 32))),
                                "custom mask admitted a parameter other than input");
                    }
                    for (auto word : used)
                        for (unsigned shift = 0; shift < 32; shift += 8)
                            serialized.push_back(static_cast<std::uint8_t>(word >> shift));
                    matcher->accept(ids[i]);
                    matcher->confirm();
                }
                require(matcher->observation().terminated, "product mask sequence did not terminate");
                auto hash = ninfer::models::frontend::sha256_hex(ninfer::models::frontend::sha256(serialized));
                if (!pass) first = hash;
                else require(hash == first, "cache eviction changed draft or committed masks");
                (void)compiled.compile(ninfer::OutputConstraint::grammar("root ::= \"evict\""), {}, {});
            }
            constexpr std::array<std::array<std::string_view, 2>, 2> expected{{
                {"15ec9763bca3dee577a1c8c57ccf41d126f5b988230fbd6a29658bc293364f77",
                 "23b0cc48033d8a6f92651664e09b169f8939b6e1eefb95f2055a796da0900623"},
                {"44dd77f40c97f094125bc77c6c1c9fb6436fa326ed215024859202d1bc846db0",
                 "82710fc6f55d47e9b92d8cab686e428bf0a4c435c76e095617f6ebee9438c8d0"}
            }};
            if (first != expected[protocol == frontend::ChatProtocol::Qwen4][tool])
                differences += std::string(protocol == frontend::ChatProtocol::Qwen4 ? "Qwen4" : "Legacy") +
                               (tool ? " custom: " : " JSON: ") + first + "\n";
        }
    }
    if (!differences.empty()) throw std::runtime_error("product masks changed:\n" + differences);
}

void qwen4_tool_contracts(ninfer::text::GrammarCompiler& compiled) {
    using frontend::ChatProtocol;
    const auto bound  = contract(schema({{"type", "integer"}}), true);
    const auto first  = call("7");
    const auto second = call("8");
    for (std::string_view delimiter : {"", "\n"}) {
        const auto calls = first + std::string(delimiter) + second;
        require(accepts(compiled, *bound, "</think>" + calls, {}, ChatProtocol::Qwen4, "</think>"),
                "Qwen4 grammar rejected tight empty thinking and adjacent calls");
        require(accepts(compiled, *bound, "abc</think>content" + calls, {}, ChatProtocol::Qwen4,
                        "</think>"),
                "Qwen4 grammar rejected tight content before the first call");
    }
    require(!accepts(compiled, *bound, first + second),
            "legacy grammar started accepting adjacent calls");
    ninfer::ToolChoice one;
    one.parallel      = false;
    const auto single = contract(schema({{"type", "integer"}}), true, one);
    require(!accepts(compiled, *single, first + second, {}, ChatProtocol::Qwen4),
            "Qwen4 grammar ignored the parallel-tool policy");
}

void run() {
    name_transactions();
    auto compiled = compiler();
    product_mask_identity();
    qwen4_tool_contracts(compiled);
    {
        const std::vector<std::string> definitions{
            R"({"type":"function","x-ninfer-tool-kind":"custom","function":{"name":"call","parameters":{"type":"object","properties":{"input":{"type":"string"}}}}})"};
        const auto custom = frontend::select_tool_call_contract(
            frontend::build_tool_call_output_contract(definitions), {});
        for (auto protocol : {frontend::ChatProtocol::Legacy, frontend::ChatProtocol::Qwen4}) {
            const std::string raw = "<tool_call>\n<function=call>\n<parameter=input>\n{\"a\":true}\n"
                                    "</parameter>\n</function>\n</tool_call>";
            require(accepts(compiled, *custom, raw, {}, protocol) &&
                        !accepts(compiled, *custom, call("opaque"), {}, protocol) &&
                        !accepts(compiled, *custom, "<tool_call>\n<function=call>\n</function>\n</tool_call>", {}, protocol),
                    "custom grammar did not require exactly its opaque input");
        }
    }
    basic_contracts(compiled);
    parameter_names(compiled);
    selected_contracts(compiled);
    json_body_contracts(compiled);
    ninfer::ToolChoice required;
    required.mode = ninfer::ToolChoiceMode::Required;
    auto fixed =
        contract(schema({{"type", "integer"}, {"minimum", 2}, {"maximum", 3}}), true, required);
    require(accepts(compiled, *fixed, call("2")), "strict integer rejected");
    require(!accepts(compiled, *fixed, call("4")), "integer range ignored");
    require(!accepts(compiled, *fixed, call("\"2\"")), "integer coerced from string");
    require(!accepts(compiled, *fixed, "ordinary answer"), "required choice admitted text");
    require(accepts(compiled, *fixed, call("2") + "\n" + call("3")), "parallel calls rejected");
    required.parallel = false;
    auto single       = contract(schema({{"type", "integer"}}), true, required);
    require(!accepts(compiled, *single, call("2") + "\n" + call("3")),
            "single choice admitted second call");
    auto automatic = contract(schema({{"type", "string"}}), true);
    require(accepts(compiled, *automatic, "ordinary answer"), "auto rejected plain text");
    require(accepts(compiled, *automatic, "Calling.\n\n" + call("你好")),
            "auto rejected preface/call");
    require(!accepts(compiled, *automatic,
                     "<tool_call>\n<function=unknown>\n</function>\n</tool_call>"),
            "auto escaped through free text");
    auto disabled = required;
    disabled.mode = ninfer::ToolChoiceMode::None;
    auto no_tools = contract(schema({{"type", "string"}}), true, disabled);
    require(accepts(compiled, *no_tools, "ordinary answer") &&
                !accepts(compiled, *no_tools, call("a")),
            "none allowed a tool marker");
    ninfer::ToolChoice basic;
    basic.constraints = ninfer::ToolConstraintMode::Basic;
    auto structure    = contract(schema({{"type", "integer"}, {"minimum", 2}}), false, basic);
    require(accepts(compiled, *structure, call("\"not an integer\"")),
            "basic unexpectedly enforced argument types");
    auto bounded =
        contract(schema({{"type", "string"}, {"minLength", 1}, {"maxLength", 2}}), true, required);
    require(accepts(compiled, *bounded, call("😀")), "Unicode length mismatch");
    require(!accepts(compiled, *bounded, call("abc")), "length bound dropped");
    auto patterned = contract(schema({{"type", "string"}, {"pattern", "p"}}), true, required);
    require(accepts(compiled, *patterned, call("apple")), "raw pattern lost search semantics");
    require(!accepts(compiled, *patterned, call("none")), "raw pattern ignored");
    auto intersection = contract(
        schema({{"type", "string"}, {"pattern", "你|😀"}, {"minLength", 2}, {"maxLength", 3}}),
        true, required);
    require(accepts(compiled, *intersection, call("你好")) &&
                accepts(compiled, *intersection, call("😀ab")) &&
                !accepts(compiled, *intersection, call("你")) &&
                !accepts(compiled, *intersection, call("你abc")) &&
                !accepts(compiled, *intersection, call("abc")),
            "strict string conjunction lost pattern or Unicode length");
    auto conjunction = contract(schema({{"allOf",
                                         {Json{{"type", "string"}, {"pattern", "a"}},
                                          Json{{"pattern", "b"}, {"maxLength", 3}}}}}),
                                true, required);
    require(accepts(compiled, *conjunction, call("ab")) &&
                !accepts(compiled, *conjunction, call("aaaa")),
            "strict parameter domain disagrees with normalized conjunction");
    const auto value = std::string("  你好\n");
    frontend::ToolCallOutputDecoder decoder(automatic, 64);
    const auto text = call(value);
    unsigned started = 0, ended = 0;
    bool argument_before_end = false;
    std::string streamed;
    for (const char& c : text) {
        for (const auto& event : decoder.feed(std::string_view(&c, 1))) {
            if (std::holds_alternative<ninfer::ToolCallStart>(event)) {
                require(started++ == 0, "strict call started twice");
            } else if (const auto* delta = std::get_if<ninfer::ToolArgumentsDelta>(&event)) {
                require(started == 1 && !ended, "strict delta outside a call");
                streamed += delta->text;
                argument_before_end |= !delta->text.empty() && &c != &text.back();
            } else if (const auto* end = std::get_if<ninfer::ToolCallEnd>(&event)) {
                require(ended++ == 0 && end->status == ninfer::ToolCallStatus::Complete,
                        "strict call ended twice or incompletely");
            } else require(false, "strict tool bytes leaked as assistant content");
        }
    }
    auto result = finish(decoder);
    require(started == 1 && ended == 1 && argument_before_end && result.tool_calls.size() == 1 &&
                streamed == result.tool_calls[0].arguments_json &&
                Json::parse(result.tool_calls[0].arguments_json)["x"] == value,
            "raw string changed");
    auto nested           = contract(schema({{"type", "object"},
                                             {"properties", {{"s", {{"type", "string"}}}}},
                                             {"required", {"s"}},
                                             {"additionalProperties", false}}),
                                     true, required);
    const auto json_value = std::string(R"({"s": "</parameter>"})");
    require(accepts(compiled, *nested, call(json_value)), "nested marker rejected");
    frontend::ToolCallOutputDecoder json_decoder(nested, 64);
    (void)feed(json_decoder, call(json_value));
    require(Json::parse(finish(json_decoder).tool_calls[0].arguments_json)["x"]["s"] ==
                "</parameter>",
            "nested marker broke parser");
    const auto two = call("2") + "\n" + call("3");
    for (auto reason : {ninfer::FinishReason::OutputLimit, ninfer::FinishReason::Cancelled})
        for (std::size_t cut = 0; cut < two.size(); ++cut) {
            frontend::ToolCallOutputDecoder truncated(fixed, 64);
            (void)feed(truncated, std::string_view(two).substr(0, cut));
            const auto output = finish(truncated, reason);
            require(completed(output.tool_calls) == (cut >= call("2").size() ? 1 : 0),
                    "interruption lost a complete call");
        }
    const auto seed = call("你好").substr(0, call("你好").size() - 20);
    frontend::ToolCallOutputDecoder continuation(automatic, 64);
    continuation.initialize_continuation(seed);
    auto match = frontend::compile_tool_grammar(compiled, *automatic, {}, seed);
    (void)feed(continuation, std::string_view(call("你好")).substr(seed.size()));
    require(finish(continuation).tool_calls.size() == 1, "continuation did not complete the call");
    bool rejected = false;
    try {
        (void)contract(schema({{"type", {"string", "null"}}}), true, required);
    } catch (const ninfer::RequestError&) { rejected = true; }
    require(rejected, "ambiguous top-level representation accepted");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--probe") {
            auto compiled = compiler();
            std::string line;
            while (std::getline(std::cin, line)) {
                Json response;
                try {
                    const auto input = Json::parse(line);
                    ninfer::ToolChoice choice;
                    choice.mode           = ninfer::ToolChoiceMode::Required;
                    auto bound            = contract(input.at("schema"), true, choice);
                    response["accepted"]  = Json::array();
                    response["arguments"] = Json::array();
                    for (const auto& text : input.at("candidates")) {
                        bool allowed = accepts(compiled, *bound, text.get<std::string>());
                        response["accepted"].push_back(allowed);
                        if (allowed) {
                            frontend::ToolCallOutputDecoder decode(bound, 64);
                            (void)feed(decode, text.get<std::string>());
                            response["arguments"].push_back(
                                Json::parse(finish(decode).tool_calls[0].arguments_json));
                        } else
                            response["arguments"].push_back(nullptr);
                    }
                } catch (const std::exception& error) { response = {{"error", error.what()}}; }
                std::cout << response.dump() << '\n';
            }
        } else {
            run();
            std::cout << "tool constraints passed\n";
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
