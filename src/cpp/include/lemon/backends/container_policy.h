#pragma once

#include <optional>
#include <string>
#include <vector>

namespace lemon {

struct ContainerPinSource {
    std::string source;
    std::string recipe;
    std::string backend;
};

struct ContainerUser {
    unsigned uid;
    unsigned gid;
};

struct ContainerPolicy {
    std::string repository;
    ContainerPinSource pin;
    std::vector<std::string> devices;
    std::vector<std::string> cap_add;
    std::string policy;
    std::string network;
    std::string teardown;
    int stop_grace_seconds = 10;
    std::optional<ContainerUser> user;
    std::vector<std::string> former_images;
};

}
