// Back-compat conformance corpus runner (#2425).
//
// Replays every golden case under test/conformance/routing/ through the real
// routing engine and asserts the emitted Decision (via the production
// route_decision_to_json serializer) equals the recorded expectation: same
// fields, same values. Any drift is a back-compat violation.
//
// Deterministic cases need no backend. Model-backed cases bind the engine to
// FakeClassifierServices and declare the answers it returns, so a case tests
// the engine's threshold and selection logic rather than a real model's floats.

#include "conformance_decision_compare.h"
#include "conformance_row_checks.h"
#include "fake_classifier_services.h"
#include "lemon/route_decision_response.h"
#include "lemon/route_context.h"
#include "lemon/routing_classifier_services.h"
#include "lemon/routing_policy.h"
#include "lemon/routing_policy_parser.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#ifndef CONFORMANCE_CORPUS_DIR
#define CONFORMANCE_CORPUS_DIR "test/conformance/routing"
#endif

namespace fs = std::filesystem;

using lemon::Decision;
using lemon::RoutePolicy;
using lemon::RoutingPolicyEngine;
using lemon::json;

static int g_failures = 0;

static void check(const std::string& name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++g_failures;
}

// A failed check with an indented detail line (an error message, usually).
static void fail(const std::string& name, const std::string& detail) {
    check(name, false);
    std::printf("  %s\n", detail.c_str());
}

static std::string read_file_text(const fs::path& path) {
    std::ifstream in(path);
    if (!in) {
        throw std::runtime_error("could not open " + path.string());
    }
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// fs::relative resolves the path, so it throws on entries the corpus should reject
// (a symlink loop, for one). Labels must survive those.
static std::string rel_label(const fs::path& path, const fs::path& root) {
    std::error_code ec;
    const fs::path rel = fs::relative(path, root, ec);
    return (ec || rel.empty()) ? path.lexically_relative(root).generic_string() : rel.generic_string();
}

struct DirEntries {
    std::vector<fs::path> dirs;
    std::vector<fs::path> non_dirs;
};

static DirEntries list_entries(const fs::path& dir, std::error_code& ec) {
    DirEntries entries;
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        auto& bucket = it->is_directory(ec) ? entries.dirs : entries.non_dirs;
        bucket.push_back(it->path());
    }
    std::sort(entries.dirs.begin(), entries.dirs.end());
    std::sort(entries.non_dirs.begin(), entries.non_dirs.end());
    return entries;
}

// A leaf tier directory must hold exactly policies.json + cases.jsonl and no
// subdirectory. Returns true only when it is well-formed; every deviation is a
// hard failure, not a silent skip.
static bool is_valid_tier_dir(const fs::path& tier_dir, const fs::path& root) {
    const std::string rel = rel_label(tier_dir, root);

    std::error_code policies_ec;
    std::error_code cases_ec;
    const bool has_policies = fs::exists(tier_dir / "policies.json", policies_ec);
    const bool has_cases = fs::exists(tier_dir / "cases.jsonl", cases_ec);
    std::error_code sec;
    const DirEntries nested = list_entries(tier_dir, sec);

    bool ok = true;
    if (policies_ec || cases_ec) {
        fail(rel + ": entries are readable", (policies_ec ? policies_ec : cases_ec).message());
        ok = false;
    } else if (!has_policies || !has_cases) {
        const std::string missing = (!has_policies && !has_cases)
                                        ? "policies.json and cases.jsonl"
                                        : (!has_policies ? "policies.json" : "cases.jsonl");
        fail(rel + ": has policies.json + cases.jsonl", "missing " + missing);
        ok = false;
    }
    if (sec) {
        fail(rel + ": is readable", sec.message());
        ok = false;
    } else {
        if (!nested.dirs.empty()) {
            check(rel + ": is a leaf (no subdirectories)", false);
            ok = false;
        }
        for (const auto& entry : nested.non_dirs) {
            const std::string fname = entry.filename().string();
            if (fname != "policies.json" && fname != "cases.jsonl") {
                check(rel_label(entry, root) + ": is policies.json or cases.jsonl", false);
                ok = false;
            }
        }
    }
    return ok;
}

// The schema versions and tiers the corpus must contain. Listing them explicitly
// means a renamed or deleted tier fails the run instead of quietly dropping its
// coverage while the other tiers stay green.
static const std::map<std::string, std::set<std::string>> kExpectedTiers = {
    {"1", {"l0a", "l1", "l2", "l3"}},
};

// Corpus layout is exactly routing/<version>/<tier>/{policies.json,cases.jsonl},
// with the version and tier sets given by kExpectedTiers. Anything off that
// shape — stray files, a missing file or tier, an unknown version or tier, an
// extra nesting level, an unreadable dir — is a hard failure, not silently skipped.
static std::vector<fs::path> find_tier_dirs(const fs::path& root) {
    std::vector<fs::path> dirs;
    std::error_code ec;
    const DirEntries root_entries = list_entries(root, ec);
    if (ec) {
        fail(root.generic_string() + ": is readable", ec.message());
        return dirs;
    }
    // README.md is the only file that belongs at the root. Anything else there is a
    // corpus file dropped one level too high, where no tier would ever read it.
    for (const auto& stray : root_entries.non_dirs) {
        if (stray.filename() != "README.md") {
            check(rel_label(stray, root) + ": is README.md", false);
        }
    }
    std::set<std::string> seen_versions;
    for (const auto& version : root_entries.dirs) {
        const auto expected = kExpectedTiers.find(version.filename().string());
        if (expected == kExpectedTiers.end()) {
            check(rel_label(version, root) + ": is a known schema version", false);
            continue;
        }
        seen_versions.insert(expected->first);
        std::error_code vec;
        const DirEntries version_entries = list_entries(version, vec);
        if (vec) {
            fail(rel_label(version, root) + ": is readable", vec.message());
            continue;
        }
        for (const auto& stray : version_entries.non_dirs) {
            check(rel_label(stray, root) + ": is a tier directory", false);
        }
        std::set<std::string> seen_tiers;
        for (const auto& tier_dir : version_entries.dirs) {
            const std::string tier = tier_dir.filename().string();
            if (expected->second.count(tier) == 0) {
                check(rel_label(tier_dir, root) + ": is a known tier", false);
                continue;
            }
            seen_tiers.insert(tier);
            if (is_valid_tier_dir(tier_dir, root)) {
                dirs.push_back(tier_dir);
            }
        }
        for (const auto& tier : expected->second) {
            if (seen_tiers.count(tier) == 0) {
                check(expected->first + "/" + tier + ": exists", false);
            }
        }
    }
    for (const auto& [version, tiers] : kExpectedTiers) {
        if (seen_versions.count(version) == 0) {
            check(version + ": exists", false);
        }
    }
    return dirs;
}

static bool parse_vector(const json& value, std::vector<float>& out) {
    if (!value.is_array()) return false;
    out.clear();
    for (const auto& item : value) {
        if (!item.is_number()) return false;
        out.push_back(item.get<float>());
    }
    return true;
}

// A case's stub answers. Every embedding is keyed by the text it is returned
// for, including the routing input's own text. A null answer makes that service
// fail, so the classifier's on_error applies.
//
//   {"embed":                    {"<model>": {"<text>": [numbers] | null}},
//    "run_classifier":           {"<model>": {"<label>": number} | null},
//    "run_zero_shot_classifier": {"<model>": {"<label>": number} | null
//                                            | {"scores": {"<label>": number},
//                                               "truncated": bool}},
//    "chat":                     {"<model>": "<reply>" | null}}
//
// A zero_shot classifier only accepts scores for exactly the labels it declared,
// so its answer must name every one of them and no others. Its wrapper form adds
// the backend's report on whether it cut the input text to fit its window; a row
// that uses the wrapper must state `truncated` either way. The bare form carries
// no report, like a backend before ort-server 0.4.0.
static bool apply_row_services(lemon::testing::FakeClassifierServices& fake, const json& spec,
                               const std::string& where) {
    if (!spec.is_object()) {
        check(where + ": is an object", false);
        return false;
    }
    const std::vector<std::string> unknown = lemon::conformance::unknown_service_names(spec);
    for (const auto& service_name : unknown) {
        check(where + ": unknown service '" + service_name + "'", false);
    }
    if (!unknown.empty()) {
        return false;
    }
    bool ok = true;
    for (auto service = spec.begin(); service != spec.end(); ++service) {
        const std::string& name = service.key();
        if (!service.value().is_object()) {
            check(where + "." + name + ": is a model -> answer map", false);
            ok = false;
            continue;
        }
        for (auto model = service.value().begin(); model != service.value().end(); ++model) {
            const json& answer = model.value();
            const std::string label = where + "." + name + "." + model.key();
            if (name == "embed") {
                if (!answer.is_object()) {
                    check(label + ": is a text -> vector map", false);
                    ok = false;
                    continue;
                }
                for (auto text = answer.begin(); text != answer.end(); ++text) {
                    std::vector<float> vec;
                    if (text.value().is_null()) {
                        fake.set_embed_failure(model.key(), text.key());
                    } else if (parse_vector(text.value(), vec)) {
                        fake.set_embedding(model.key(), text.key(), std::move(vec));
                    } else {
                        check(label + "." + text.key() + ": is a number array or null", false);
                        ok = false;
                    }
                }
            } else if (name == "run_classifier" || name == "run_zero_shot_classifier") {
                const bool zero_shot = (name == "run_zero_shot_classifier");
                if (answer.is_null()) {
                    if (zero_shot) {
                        fake.set_zero_shot_failure(model.key());
                    } else {
                        fake.set_classifier_failure(model.key());
                    }
                    continue;
                }
                // A zero-shot answer may wrap its scores to also report the cut:
                // {"scores": {...}, "truncated": true|false}. The bare form reports
                // nothing.
                const bool wrapped = zero_shot && answer.is_object() &&
                                     answer.contains("scores") && answer["scores"].is_object();
                const json& score_map = wrapped ? answer["scores"] : answer;
                std::optional<bool> truncated;
                if (wrapped) {
                    if (!answer.contains("truncated") || !answer["truncated"].is_boolean()) {
                        check(label + ".truncated: the wrapper form declares a boolean", false);
                        ok = false;
                        continue;
                    }
                    truncated = answer["truncated"].get<bool>();
                }

                std::map<std::string, double> scores;
                bool scores_ok = score_map.is_object();
                for (auto score = score_map.begin(); scores_ok && score != score_map.end();
                     ++score) {
                    if (!score.value().is_number()) {
                        scores_ok = false;
                        break;
                    }
                    scores[score.key()] = score.value().get<double>();
                }
                if (!scores_ok) {
                    check(label + ": is a label -> number map or null", false);
                    ok = false;
                    continue;
                }
                if (zero_shot) {
                    fake.set_zero_shot_scores(model.key(), std::move(scores), truncated);
                } else {
                    fake.set_classifier_scores(model.key(), std::move(scores));
                }
            } else {
                if (answer.is_null()) {
                    fake.set_chat_failure(model.key());
                } else if (answer.is_string()) {
                    fake.set_chat_reply(model.key(), answer.get<std::string>());
                } else {
                    check(label + ": is a string or null", false);
                    ok = false;
                }
            }
        }
    }
    return ok;
}

static void report_mismatch(const json& expected, const json& produced,
                            const std::vector<std::string>& mismatches) {
    std::printf("  expected: %s\n", expected.dump().c_str());
    std::printf("  produced: %s\n", produced.dump().c_str());
    std::printf("  %zu field(s) differ:\n", mismatches.size());
    for (const auto& mismatch : mismatches) {
        std::printf("    %s\n", mismatch.c_str());
    }
}

// A tier's policies.json is a name -> policy map; a case selects one by its
// policy_name, so a name declared twice makes that selection ambiguous. A key
// declared twice deeper in the file (a second default_model, say) is just as bad:
// nlohmann keeps the last one, so the file would not say what it routes with. The
// version directory name (the tier's parent) is the schema major every policy must
// declare, so a policy under the wrong version cannot pass unnoticed. Read once per
// tier.
static std::optional<json> load_policies_json(const fs::path& tier_dir, const std::string& rel) {
    json policies_json;
    std::string text;
    try {
        text = read_file_text(tier_dir / "policies.json");
        policies_json = json::parse(text);
    } catch (const std::exception& e) {
        fail(rel + ": policies.json parses", e.what());
        return std::nullopt;
    }
    if (!policies_json.is_object() || policies_json.empty()) {
        check(rel + ": policies.json is a non-empty name -> policy map", false);
        return std::nullopt;
    }
    const std::vector<std::string> duplicates = lemon::conformance::duplicate_object_keys(text);
    for (const auto& path : duplicates) {
        check(rel + ": policies.json declares '" + path + "' once", false);
    }
    if (!duplicates.empty()) return std::nullopt;
    const std::string directory_version = tier_dir.parent_path().filename().string();
    bool ok = true;
    for (auto it = policies_json.begin(); it != policies_json.end(); ++it) {
        const json& policy = it.value();
        if (!policy.is_object() || !policy.contains("version") || !policy["version"].is_string() ||
            policy["version"].get<std::string>() != directory_version) {
            check(rel + "/" + it.key() + ": policy version matches schema-major directory", false);
            ok = false;
        }
    }
    return ok ? std::optional<json>(std::move(policies_json)) : std::nullopt;
}

// Built per case: a semantic_similarity classifier caches its embeddings on its
// own instance, so a shared policy would pin every case to the first's vectors.
static std::optional<RoutePolicy> build_policy(
    const json& policy_json, const std::string& rel,
    const lemon::RoutingPolicyParseOptions& options = lemon::RoutingPolicyParseOptions{}) {
    try {
        return lemon::parse_route_policy_collection(policy_json, options);
    } catch (const std::exception& e) {
        fail(rel + ": route policy builds", e.what());
        return std::nullopt;
    }
}

// A policy can parse and still fail to compile (bad nesting, unresolved
// classifier ref), so rule compilation gets its own guard.
static std::optional<RoutingPolicyEngine> compile_engine(RoutePolicy policy,
                                                         lemon::ClassifierServices services,
                                                         const std::string& rel) {
    try {
        return RoutingPolicyEngine(std::move(policy), std::move(services));
    } catch (const std::exception& e) {
        fail(rel + ": policy engine compiles", e.what());
        return std::nullopt;
    }
}

// One case per non-blank line. A row must be an object carrying a request and a
// decision, type the request fields the runner reads, name a policy_name, hold no key
// outside the allowlist, declare no key twice inside any of its objects, and have a
// case_name unique within its policy:
// the coverage matrix maps one behavior to one named case, and (policy_name,
// case_name) is that case's identity. `seen_by_policy` tracks the case_names
// already accepted under each policy_name.
static std::optional<json> read_case_row(const std::string& line, const std::string& rel, int line_no,
                                         std::map<std::string, std::set<std::string>>& seen_by_policy) {
    const std::string where = rel + ": cases.jsonl line " + std::to_string(line_no);

    json row;
    try {
        row = json::parse(line);
    } catch (const std::exception& e) {
        fail(where + " parses", e.what());
        return std::nullopt;
    }
    // Checked on the raw line: nlohmann has already dropped all but the last of two
    // identically-named keys by the time the row is a json object.
    const std::vector<std::string> duplicates = lemon::conformance::duplicate_object_keys(line);
    for (const auto& path : duplicates) {
        check(where + " declares '" + path + "' once", false);
    }
    if (!duplicates.empty()) {
        return std::nullopt;
    }
    if (!row.is_object() || !row.contains("request") || !row.contains("decision") ||
        !row["request"].is_object() || !row["decision"].is_object()) {
        check(where + " has object request+decision", false);
        return std::nullopt;
    }
    const std::vector<std::string> mistyped =
        lemon::conformance::mistyped_request_fields(row["request"]);
    for (const auto& field : mistyped) {
        check(where + " request." + field, false);
    }
    if (!mistyped.empty()) {
        return std::nullopt;
    }
    const std::vector<std::string> unknown_keys = lemon::conformance::unknown_row_keys(row);
    for (const auto& key : unknown_keys) {
        check(where + " unknown key '" + key + "'", false);
    }
    if (!unknown_keys.empty()) {
        return std::nullopt;
    }
    const auto policy_it = row.find("policy_name");
    if (policy_it == row.end() || !policy_it->is_string() || policy_it->get<std::string>().empty()) {
        check(where + " has a policy_name", false);
        return std::nullopt;
    }
    const std::string policy_name = policy_it->get<std::string>();
    if (!lemon::conformance::name_chars_ok(policy_name)) {
        check(where + " policy_name '" + policy_name + "' has no separator or whitespace", false);
        return std::nullopt;
    }
    switch (lemon::conformance::check_case_name(row, seen_by_policy[policy_name])) {
        case lemon::conformance::NameStatus::kMissing:
            check(where + " has a case_name", false);
            return std::nullopt;
        case lemon::conformance::NameStatus::kNotString:
            check(where + " case_name is a string", false);
            return std::nullopt;
        case lemon::conformance::NameStatus::kDuplicate:
            check(where + " duplicate case name '" + policy_name + "::" + row.value("case_name", "") + "'", false);
            return std::nullopt;
        case lemon::conformance::NameStatus::kInvalidChars:
            check(where + " case_name '" + row.value("case_name", "") +
                      "' has no separator or whitespace",
                  false);
            return std::nullopt;
        case lemon::conformance::NameStatus::kOk:
            break;
    }
    // check_case_name accepted it, so "case_name" is a non-empty string here.
    seen_by_policy[policy_name].insert(row.value("case_name", ""));
    return row;
}

// The trace conditions whose score the engine computes instead of copying from a stub
// answer. Only a semantic_similarity score goes through a cosine, so only it can differ
// in its last bits between CI runners; every other score is compared exactly. Built per
// policy because an id like `topic` names a semantic_similarity classifier in one tier
// and a plain `classifier` in another.
static std::set<std::string> computed_score_conditions(const RoutePolicy& policy) {
    std::set<std::string> conditions;
    for (const auto& entry : policy.classifiers) {
        if (entry.second && entry.second->type() == "semantic_similarity") {
            conditions.insert("classifier:" + entry.first);
        }
    }
    return conditions;
}

static int g_validate_compared = 0;
static int g_validate_total_chars_aligned = 0;

// /v1/routing/validate builds its context from the prompt and four flags. The same
// row must then route the same way as the real request. validate has no earlier
// turns, so it counts only the prompt in total_chars; that one field is aligned.
static void check_validate_matches(const json& policy_json, const json& row,
                                   const lemon::RouteContext& request_context,
                                   const Decision& live, const std::string& name) {
    const auto& params = request_context.params;
    lemon::RouteContext validate_context = lemon::route_context_for_prompt(
        request_context.input, params.has_tools, params.has_images, params.turn_count,
        request_context.metadata);
    if (validate_context.params.total_chars != params.total_chars) {
        validate_context.params.total_chars = params.total_chars;
        ++g_validate_total_chars_aligned;
    }
    lemon::testing::FakeClassifierServices fake;
    if (row.contains("services") && !apply_row_services(fake, row.at("services"), name + ".services")) {
        return;
    }
    std::optional<RoutePolicy> policy =
        build_policy(policy_json, name, lemon::routing_validate_parse_options());
    if (!policy) return;
    std::optional<RoutingPolicyEngine> engine = compile_engine(std::move(*policy), fake.make(), name);
    if (!engine) return;
    const Decision validated = engine->route(validate_context, false);
    ++g_validate_compared;
    const bool same = validated.route_to == live.route_to &&
                      validated.matched_rule == live.matched_rule &&
                      validated.default_used == live.default_used;
    check(name + ": /v1/routing/validate gives the same decision", same);
    if (!same) {
        std::printf("    live: %s (%s)  validate: %s (%s)\n", live.route_to.c_str(),
                    live.matched_rule.c_str(), validated.route_to.c_str(),
                    validated.matched_rule.c_str());
    }
}

static Decision run_case(const RoutingPolicyEngine& engine, const lemon::RouteContext& request_context,
                     const lemon::testing::FakeClassifierServices& fake, const json& row,
                     const std::string& name) {
    const Decision decision = engine.route(request_context, row.at("request").value("route_trace", false));

    const json produced = lemon::route_decision_to_json(decision);
    const json& expected = row.at("decision");

    const std::vector<std::string> mismatches =
        lemon::conformance::compare_decision(expected, produced,
                                             computed_score_conditions(engine.policy()));

    // A backend call the case did not stub means the decision rests on a
    // placeholder default, so it fails regardless of whether the fields matched.
    const std::vector<std::string> unexpected = fake.unexpected_calls();
    // The mirror: a declared answer no call consumed. The case names a model, text
    // or service the engine never asks for, so the stub is a typo or left over from
    // an earlier version of the case.
    const std::vector<std::string> unused = fake.unused_stubs();
    const bool ok = mismatches.empty() && unexpected.empty() && unused.empty();
    check(name, ok);
    if (!unexpected.empty()) {
        std::printf("  unstubbed backend call(s):\n");
        for (const auto& call : unexpected) std::printf("    %s\n", call.c_str());
    }
    if (!unused.empty()) {
        std::printf("  declared but never called:\n");
        for (const auto& stub : unused) std::printf("    %s\n", stub.c_str());
    }
    if (!mismatches.empty()) {
        report_mismatch(expected, produced, mismatches);
    }
    return decision;
}

static bool is_blank(const std::string& line) {
    return line.find_first_not_of(" \t\r\n") == std::string::npos;
}

static int run_tier_dir(const fs::path& tier_dir, const fs::path& root) {
    const std::string rel = rel_label(tier_dir, root);

    // Read the tier's policies once, up front, so a bad policy fails here instead
    // of on whichever case uses it first.
    const std::optional<json> policies_json = load_policies_json(tier_dir, rel);
    if (!policies_json) return 0;

    // Build + compile each policy once too, so a structurally bad policy fails the
    // whole tier here rather than on whichever case uses it first. Compile never
    // calls the services, so an empty fake is enough. The per-case build below stays.
    for (auto it = policies_json->begin(); it != policies_json->end(); ++it) {
        const std::string prel = rel + "/" + it.key();
        lemon::testing::FakeClassifierServices probe;
        std::optional<RoutePolicy> probe_policy = build_policy(it.value(), prel);
        if (!probe_policy) return 0;
        if (!compile_engine(std::move(*probe_policy), probe.make(), prel)) return 0;
    }

    std::ifstream cases(tier_dir / "cases.jsonl");
    if (!cases) {
        check(rel + ": cases.jsonl opens", false);
        return 0;
    }

    int executed = 0;
    int line_no = 0;
    std::string line;
    std::map<std::string, std::set<std::string>> seen_by_policy;
    std::set<std::string> used_policies;
    while (std::getline(cases, line)) {
        ++line_no;
        if (is_blank(line)) continue;

        std::optional<json> row = read_case_row(line, rel, line_no, seen_by_policy);
        if (!row) continue;

        const std::string policy_name = row->at("policy_name").get<std::string>();
        // "::" marks where the tier's real directory path stops; the two names after
        // it are JSON field values, not directories.
        const std::string name = rel + "::" + policy_name + "::" + row->at("case_name").get<std::string>();

        const auto policy_entry = policies_json->find(policy_name);
        if (policy_entry == policies_json->end()) {
            check(name + ": policy_name is defined in policies.json", false);
            continue;
        }
        used_policies.insert(policy_name);

        const json& request = row->at("request");
        const lemon::RouteContext request_context = lemon::build_route_context(request, request.value("model", ""));

        // Fresh fake, policy and engine per case; the fake outlives the engine.
        lemon::testing::FakeClassifierServices fake;
        if (row->contains("services") && !apply_row_services(fake, row->at("services"), name + ".services")) {
            continue;
        }

        std::optional<RoutePolicy> policy = build_policy(policy_entry.value(), name);
        if (!policy) continue;
        std::optional<RoutingPolicyEngine> engine = compile_engine(std::move(*policy), fake.make(), name);
        if (!engine) continue;

        const Decision live = run_case(*engine, request_context, fake, *row, name);
        check_validate_matches(policy_entry.value(), *row, request_context, live, name);
        ++executed;
    }

    check(rel + ": cases.jsonl has at least one case", executed > 0);
    // Every declared policy must be exercised by at least one case; an unused
    // policy is dead weight the corpus should not carry silently.
    for (auto it = policies_json->begin(); it != policies_json->end(); ++it) {
        check(rel + "::" + it.key() + ": policy is used by at least one case", used_policies.count(it.key()) != 0);
    }
    return executed;
}

int main() {
    const fs::path root = CONFORMANCE_CORPUS_DIR;
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        check(root.generic_string() + ": is a directory", false);
        if (ec) std::printf("  %s\n", ec.message().c_str());
        return 1;
    }

    const std::vector<fs::path> tier_dirs = find_tier_dirs(root);
    if (tier_dirs.empty()) {
        check(root.generic_string() + ": has at least one valid tier dir", false);
        return 1;
    }
    int total_cases = 0;
    for (const auto& tier_dir : tier_dirs) {
        total_cases += run_tier_dir(tier_dir, root);
    }
    check("corpus has at least one case", total_cases > 0);
    check("at least one case is compared with /v1/routing/validate", g_validate_compared > 0);
    std::printf("\n%d case(s) executed across %zu tier dir(s)\n", total_cases, tier_dirs.size());
    std::printf("%d case(s) compared with /v1/routing/validate; total_chars aligned in %d\n",
                g_validate_compared, g_validate_total_chars_aligned);

    std::printf("\n%s\n", g_failures == 0 ? "ALL CONFORMANCE CASES PASSED" : "CONFORMANCE CASES FAILED");
    return g_failures == 0 ? 0 : 1;
}
