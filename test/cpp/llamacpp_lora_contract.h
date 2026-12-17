#pragma once

#include <algorithm>
#include <nlohmann/json.hpp>

inline bool remove_registered_lora(nlohmann::json& definition, bool container = false) {
    using Json = nlohmann::json;
    auto& merge = definition.at("merge");
    auto& artifacts = merge.at("artifacts");
    const Json condition = {{"not", {{"eq", Json::array({Json{{"ref", "/artifacts/lora"}}, ""})}}}};
    const Json artifact = {{"role", "lora"}, {"strategy", "resolved_path"}, {"check", "nonempty"},
        {"required_when", false}, {"missing_error", "Optional LoRA path is unavailable"}};
    const Json arg = {{"id", "lora"}, {"flag", "--lora"}, {"value", {{"ref", "/artifacts/lora"}}},
        {"when", condition}, {"reserve", "never"}};
    auto& launch = merge.at("launch");
    auto& argv = launch.at("argv");
    const auto item = std::find(argv.begin(), argv.end(), arg);
    if (!artifacts.contains("lora") || artifacts.at("lora") != artifact || item == argv.end()) {
        return false;
    }
    argv.erase(item);
    artifacts.erase("lora");
    if (container) {
        auto& mounts = launch.at("mounts");
        const Json mount = {{"id", "lora"}, {"artifact", "lora"}, {"expand", "gguf_shards"},
            {"destination", "/mnt/models"}, {"layout", "basename_numbered"}, {"when", condition}};
        const auto mount_item = std::find(mounts.begin(), mounts.end(), mount);
        if (mount_item == mounts.end()) {
            return false;
        }
        mounts.erase(mount_item);
    }
    return true;
}
