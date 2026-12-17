#include "backend_definition_resources.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/configured/backend_definition_store.h"
#include "lemon/backends/configured/configured_backend_entry.h"
#include "lemon/backends/vllm/vllm_server.h"
#include "lemon/wrapped_server.h"
#include "../configured/configured_vllm_sdcpp_thenoise_runtime_internal.h"

#include <utility>
#include <vector>

namespace lemon::backends {

std::map<std::string, nlohmann::json> parse_vllm_metrics_text(const std::string& body) {
    static const std::vector<std::pair<std::string, std::string>> k_mappings = {
        {"vllm:kv_cache_usage_perc", "llm.vllm.gpu_cache_usage_factor"},
        {"vllm:num_requests_waiting", "llm.vllm.num_requests_waiting"},
        {"vllm:num_requests_running", "llm.vllm.num_requests_running"},
    };
    return runtime::parse_prometheus_metrics_text(body, k_mappings);
}

namespace vllm {

std::shared_ptr<const ConfiguredBackendEntry> configured_entry() {
    static const auto entry = [] {
        auto result = BackendDefinitionStore().validate({"embedded:vllm.json", k_vllm_definition, DefinitionOrigin::Builtin});
        if (!result.definition) throw DefinitionValidationError(std::move(result.diagnostics));
        return ConfiguredBackendEntry::make(result.definition, TrustedCompatibility::None);
    }();
    return entry;
}

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) { return configured_entry()->factory(ctx); }
const BackendSpec* spec() { return &configured_entry()->spec; }
const BackendOps* ops() { return configured_entry()->ops.get(); }

}
}
