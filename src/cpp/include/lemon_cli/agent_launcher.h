#pragma once

#include <string>
#include <vector>
#include <utility>

namespace lemon_tray {

struct AgentConfig {
    std::string binary_name;
    std::vector<std::string> binary_alternatives;
    std::vector<std::string> fallback_paths;
    std::vector<std::pair<std::string, std::string>> env_vars;
    std::vector<std::string> extra_args;
    std::string install_instructions;
};

struct AgentLaunchOptions {
    bool codex_use_user_config = false;
    std::string codex_model_provider = "lemonade";
};

// Returns true if the agent requires file-based config sync before launch.
bool agent_needs_config_sync(const std::string& agent);

// Build normalized origin for agent endpoints (e.g. http://localhost:13305).
std::string build_agent_server_base_url(const std::string& host, int port, bool is_ssl = false);

// Build launcher configuration for a supported agent. `is_ssl` selects the scheme
// of every server URL the agent receives.
// Returns true on success, false if agent is unknown.
bool build_agent_config(const std::string& agent,
                        const std::string& host,
                        int port,
                        bool is_ssl,
                        const std::string& model,
                        const std::string& api_key,
                        const AgentLaunchOptions& launch_options,
                        AgentConfig& config,
                        std::string& error_message);

// Locate the agent executable.
// Returns absolute or PATH-resolved executable for ProcessManager::start_process.
std::string find_agent_binary(const AgentConfig& config);

} // namespace lemon_tray
