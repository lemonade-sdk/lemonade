#pragma once

#include <string>
#include <exception>
#include <stdexcept>
#include <nlohmann/json.hpp>

namespace lemon {

using json = nlohmann::json;

// Error types as constants
namespace ErrorType {
    constexpr const char* MODEL_NOT_LOADED = "model_not_loaded";
    constexpr const char* BACKEND_ERROR = "backend_error";
    constexpr const char* NETWORK_ERROR = "network_error";
    constexpr const char* INVALID_REQUEST = "invalid_request";
    constexpr const char* UNSUPPORTED_OPERATION = "unsupported_operation";
    constexpr const char* INSTALLATION_ERROR = "installation_error";
    constexpr const char* DOWNLOAD_ERROR = "download_error";
    constexpr const char* PROCESS_ERROR = "process_error";
    constexpr const char* FILE_ERROR = "file_error";
    constexpr const char* INTERNAL_ERROR = "internal_error";
    constexpr const char* SLOTS_PINNED = "slots_pinned_error";
    constexpr const char* ROUTER_RESIDENCY_CONFLICT = "router_residency_conflict";
    constexpr const char* CONFIGURATION_ERROR = "configuration_error";
    constexpr const char* MODEL_LOAD_REFUSED = "model_load_refused";
}

// Base exception class for all Lemon errors
class LemonException : public std::exception {
public:
    LemonException(const std::string& message, const std::string& type = ErrorType::INTERNAL_ERROR)
        : message_(message), type_(type) {}

    const char* what() const noexcept override {
        return message_.c_str();
    }

    const std::string& type() const { return type_; }

    json to_json() const {
        return {
            {"error", {
                {"message", message_},
                {"type", type_}
            }}
        };
    }

protected:
    std::string message_;
    std::string type_;
};

// Specific exception types
class ModelNotLoadedException : public LemonException {
public:
    ModelNotLoadedException(const std::string& details = "")
        : LemonException("No model loaded" + (details.empty() ? "" : ": " + details),
                        ErrorType::MODEL_NOT_LOADED) {}
};

class SlotsPinnedException : public LemonException {
public:
    SlotsPinnedException(const std::string& model_type, const std::string& details = "")
        : LemonException("All loaded models of type " + model_type + " are pinned. Unload a model first." + (details.empty() ? "" : " " + details),
                        ErrorType::SLOTS_PINNED) {}
};

class RouterResidencyConflictException : public LemonException {
public:
    RouterResidencyConflictException(const std::string& incoming_model,
                                     const std::string& resident_model,
                                     const std::string& constraint)
        : LemonException(
              "Routing residency conflict: model '" + incoming_model +
                  "' cannot coexist with resident model '" + resident_model +
                  "' because " + constraint + ".",
              ErrorType::ROUTER_RESIDENCY_CONFLICT) {}
};

// The backend refuses the model as it is registered, before starting anything.
// ModelLoader::model_error() recognizes the message by its prefix.
class ModelLoadRefusedException : public LemonException {
public:
    explicit ModelLoadRefusedException(const std::string& reason)
        : LemonException("Model load refused: " + reason, ErrorType::MODEL_LOAD_REFUSED) {}
};

// The machine is misconfigured for what was asked.
// Deterministic: retrying or freeing resources cannot make it succeed,
// so callers must not treat it like a transient load failure.
class ConfigurationException : public LemonException {
public:
    explicit ConfigurationException(const std::string& message)
        : LemonException(message, ErrorType::CONFIGURATION_ERROR) {}
};

// The backend process ended, or never became ready, while its model was loading.
class BackendStartException : public std::runtime_error {
public:
    // The process did not end by itself, or its exit code is unknown. Windows
    // crash codes are negative as an int, so only this value means "unknown".
    static constexpr int kUnknownExit = -1;

    BackendStartException(const std::string& message, int exit_code)
        : std::runtime_error(message), exit_code_(exit_code) {}

    static std::string describe(const std::string& server_name, int exit_code) {
        return server_name + " failed to start" +
               (exit_code == kUnknownExit ? "" : " (exit code " + std::to_string(exit_code) + ")");
    }

    int exit_code() const { return exit_code_; }

private:
    int exit_code_;
};

// Throws `message` in place of the start failure `cause`, and keeps its exit
// code: a backend that explains a failure must not hide that it is permanent.
[[noreturn]] inline void rethrow_start_failure(const std::exception& cause, const std::string& message) {
    if (const auto* start = dynamic_cast<const BackendStartException*>(&cause)) {
        throw BackendStartException(message, start->exit_code());
    }
    throw std::runtime_error(message);
}

class BackendException : public LemonException {
public:
    BackendException(const std::string& backend, const std::string& message, int status_code = 0)
        : LemonException(backend + " error: " + message, ErrorType::BACKEND_ERROR),
          backend_(backend), status_code_(status_code) {}

    json to_json() const {
        auto j = LemonException::to_json();
        j["error"]["backend"] = backend_;
        if (status_code_ > 0) {
            j["error"]["status_code"] = status_code_;
        }
        return j;
    }

private:
    std::string backend_;
    int status_code_;
};

class NetworkException : public LemonException {
public:
    NetworkException(const std::string& message)
        : LemonException("Network error: " + message, ErrorType::NETWORK_ERROR) {}
};

class InvalidRequestException : public LemonException {
public:
    InvalidRequestException(const std::string& message)
        : LemonException("Invalid request: " + message, ErrorType::INVALID_REQUEST) {}
};

class UnsupportedOperationException : public LemonException {
public:
    UnsupportedOperationException(const std::string& operation, const std::string& backend = "")
        : LemonException(operation + " not supported" + (backend.empty() ? "" : " by " + backend),
                        ErrorType::UNSUPPORTED_OPERATION) {}
};

// Helper class for consistent error responses
class ErrorResponse {
public:
    static json create(const std::string& message,
                      const std::string& type = ErrorType::INTERNAL_ERROR,
                      const json& details = {}) {
        json error = {
            {"error", {
                {"message", message},
                {"type", type}
            }}
        };

        if (!details.empty()) {
            error["error"]["details"] = details;
        }

        return error;
    }

    static json from_exception(const LemonException& e) {
        return e.to_json();
    }

    static json from_std_exception(const std::exception& e,
                                   const std::string& type = ErrorType::INTERNAL_ERROR) {
        return create(e.what(), type);
    }
};

} // namespace lemon
