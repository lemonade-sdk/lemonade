#include "backend_definition_exports_internal.h"

#include <stdexcept>

namespace lemon::backends {

const BuiltinContainerExecutionOwner& reviewed_gufo_execution_owner() {
    static const BuiltinContainerExecutionOwner owner{{"gufo", 1},
        nlohmann::json::parse(R"owner({"address":{"source":"process_start"},"artifacts":{"draft":{"missing_error":"Optional model file is missing","required_when":false,"role":"draft","strategy":"resolved_path"},"main":{"missing_error":{"concat":["GGUF file not found for checkpoint: ",{"ref":"/model/checkpoint"}]},"required_when":true,"role":"main","strategy":"resolved_path"},"mmproj":{"missing_error":"Optional model file is missing","required_when":false,"role":"mmproj","strategy":"resolved_path"}},"backend":{"fixed":"rocm"},"confinement":"lemonade-isolated-v1","containers":{"rocm":{"cap_add":[],"devices":["/dev/dri","/dev/kfd"],"former_images":["docker.io/kyuz0/amd-strix-halo-toolboxes"],"network":"private_internal","pin":{"backend":"rocm","recipe":"gufo","source":"backend_versions"},"policy":"lemonade-isolated-v1","repository":"ghcr.io/gufo-org/toolboxes/gufo-runtime","stop_grace_seconds":10,"teardown":"stop_remove_reap","user":{"gid":1000,"uid":1000}}},"environment":{"order":"preset_first","preset":"inherit","set":[]},"execution":{"cases":[{"backends":["rocm"],"container":"rocm","id":"rocm-container","kind":"container","os":["linux"],"program":{"name":"gufo","source":"image_command"}},{"backends":["rocm"],"id":"rocm-native","kind":"native","os":["windows"],"program":{"install_policy":"always","source":"external_or_managed"}}]},"install":{"cases":[],"native":{"cases":[{"backend":["rocm"],"filename":{"concat":["gufo-",{"ref":"/install/version"},"-windows-x86_64.zip"]},"id":"rocm-windows","os":["windows"],"repo":"gufo-org/gufo"}],"errors":{"backend":{"concat":["gufo:",{"ref":"/install/backend"}," has no release download for this platform"]},"no_case":{"concat":["gufo:",{"ref":"/install/backend"}," has no release download for this platform"]},"os":{"concat":["gufo:",{"ref":"/install/backend"}," has no release download for this platform"]}},"repository_result":"full_params","strategy":"github_release","version_mapping":"container_pin_v_tag"},"strategy":"by_execution"},"kind":"local","mounts":[{"artifact":"main","destination":"/mnt/models","expand":"gguf_shards","id":"main","layout":"basename_numbered","when":{"not":{"eq":[{"ref":"/model/type"},"reranking"]}}},{"artifact":"main","destination":"/mnt/models","expand":"directory_files","id":"main-dir","layout":"basename_numbered","when":{"eq":[{"ref":"/model/type"},"reranking"]}},{"artifact":"mmproj","destination":"/mnt/models","expand":"gguf_shards","id":"mmproj","layout":"basename_numbered","when":{"all":[{"not":{"eq":[{"ref":"/model/type"},"reranking"]}},{"not":{"eq":[{"ref":"/artifacts/mmproj"},""]}}]}},{"artifact":"draft","destination":"/mnt/models","expand":"gguf_shards","id":"draft","layout":"basename_numbered","when":{"all":[{"not":{"eq":[{"ref":"/model/type"},"reranking"]}},{"not":{"eq":[{"ref":"/artifacts/draft"},""]}}]}}],"protected_environment":["HOME","LD_PRELOAD","LD_LIBRARY_PATH","PATH","HIP_VISIBLE_DEVICES","ROCR_VISIBLE_DEVICES","CUDA_VISIBLE_DEVICES"],"recipe":"gufo","working_directory":"inherit"})owner"),
        "sha256:856bed569b61e1ba49f87a1e99d584a2a6b197be97fca141d2a30ee1c258aa28"};
    return owner;
}

const BuiltinContainerExecutionOwner& reviewed_container_execution_owner(const std::string& id) {
#include "reviewed_container_owners.h"
    throw std::invalid_argument("Unknown reviewed container execution owner: " + id);
}

}
