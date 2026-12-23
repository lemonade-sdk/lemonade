#include "lemon/routing_policy.h"
#include "routing/routing_internal.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <string>

#ifndef ROUTING_SCHEMA_FILE
#define ROUTING_SCHEMA_FILE "src/cpp/resources/schemas/route_policy.schema.json"
#endif

using lemon::json;
using lemon::routing_internal::classifier_types;
using lemon::routing_internal::condition_families;
using lemon::routing_internal::route_policy_schema_text;

static int g_failures = 0;

static void check(const std::string& name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++g_failures;
}

static std::string read_without_cr(const char* path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream buffer;
    buffer << in.rdbuf();
    std::string text = buffer.str();
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c != '\r') out += c;
    }
    return out;
}

static void test_committed_schema_is_the_generated_schema() {
    const std::string committed = read_without_cr(ROUTING_SCHEMA_FILE);
    const std::string generated = route_policy_schema_text();
    check("committed schema file is readable", !committed.empty());
    if (committed.empty()) return;
    check("committed schema has the content of the generated schema",
          json::parse(committed) == json::parse(generated));
    check("committed schema is the generated text", committed == generated);
    if (committed != generated) {
        std::printf("  Edit the descriptors, not the file, then run:\n"
                    "    test_routing_policy_schema --write\n"
                    "    python test/test_schema_lock.py --update\n");
    }
}

static void test_each_descriptor_owns_its_schema_part() {
    for (const auto& family : condition_families()) {
        const json part = json::parse(family.schema);
        std::set<std::string> keys;
        for (const auto& [key, _] : part.at("properties").items()) keys.insert(key);
        check("schema part of " + family.keys.front() + " has exactly its family's keys",
              keys == std::set<std::string>(family.keys.begin(), family.keys.end()));
    }
    for (const auto& descriptor : classifier_types()) {
        const json part = json::parse(descriptor.schema);
        check("schema part of classifier type " + descriptor.type + " has its rule",
              part.contains("then") && part.at("then").is_object());
    }
}

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--write") == 0) {
        std::ofstream out(ROUTING_SCHEMA_FILE, std::ios::binary);
        out << route_policy_schema_text();
        std::printf("wrote %s\n", ROUTING_SCHEMA_FILE);
        return out ? 0 : 1;
    }

    test_each_descriptor_owns_its_schema_part();
    test_committed_schema_is_the_generated_schema();

    if (g_failures == 0) {
        std::printf("All routing policy schema tests passed.\n");
    } else {
        std::printf("%d routing policy schema test(s) failed.\n", g_failures);
    }
    return g_failures == 0 ? 0 : 1;
}
