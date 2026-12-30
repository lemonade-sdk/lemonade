"""
WrappedServer capability catalog.

Defines which features each WrappedServer (inference backend) supports,
organized by modality (matching test files).

Tests use the skip_if_unsupported decorator to skip tests for unsupported features.
"""

from functools import wraps
import os
import unittest

# Global state for current test configuration
_current_wrapped_server = None
_current_backend = None
_current_modality = None


def set_current_config(wrapped_server: str, backend: str = None, modality: str = None):
    """Set the current wrapped server, backend, and modality for capability checks."""
    global _current_wrapped_server, _current_backend, _current_modality
    _current_wrapped_server = wrapped_server
    _current_backend = backend
    _current_modality = modality


def get_current_config():
    """Get the current wrapped server, backend, and modality."""
    return _current_wrapped_server, _current_backend, _current_modality


# =============================================================================
# Modality-first capability catalog
# =============================================================================
# Top-level keys are modalities (matching test files).
# Each modality contains per-backend capabilities and test models.

CAPABILITIES = {
    "llm": {
        "llamacpp": {
            "backends": [
                "vulkan",
                "rocm",
                "cuda",
                "metal",
                "cpu",
                "system",
                "nathanw",
                "halobox",
            ],
            "supports": {
                "chat_completions": True,
                "chat_completions_streaming": True,
                "chat_completions_async": True,
                "completions": True,
                "completions_streaming": True,
                "completions_async": True,
                "responses_api": True,
                "responses_api_streaming": True,
                "embeddings": True,
                "embeddings_batch": True,
                "reranking": True,
                "tool_calls": True,
                "tool_calls_streaming": True,
                "multi_model": True,
                "stop_parameter": True,
                "echo_parameter": False,
                "generation_parameters": False,
                "slots": True,
                "tokenize": True,
                "static_max_context_window": True,
                "memory_used_bytes": True,
            },
            "test_models": {
                "llm": "LFM2-1.2B-GGUF",
                "tool_calling": "Qwen3-4B-Instruct-2507-GGUF",
                "embedding": "nomic-embed-text-v2-moe-GGUF",
                "reranking": "jina-reranker-v1-tiny-en-GGUF",
            },
        },
        "strata": {
            "backends": ["cuda", "rocm"],
            "supports": {
                "chat_completions": True,
                "chat_completions_streaming": True,
                "chat_completions_async": True,
                "responses_api": True,
                "responses_api_streaming": True,
                "tool_calls": True,
                "tool_calls_streaming": True,
                "static_max_context_window": True,
            },
            "test_models": {
                "llm": "Qwen3.6-35B-A3B-Strata",
                "tool_calling": "Qwen3.6-35B-A3B-Strata",
            },
            "chat_extra_body": {"enable_thinking": False},
            "responses_extra_body": {"reasoning": {"effort": "none"}},
        },
        "llamacpp-hrx": {
            "backends": ["hrx"],
            "supports": {"chat_completions": True},
            "test_models": {
                "llm": "Meta-Llama-3.1-8B-Instruct-HRX",
            },
        },
        # loom-serve exposes chat completions only; the bundle's preset fixes
        # the context window, and its Qwen models reason unless told not to.
        "loom": {
            "backends": ["hrx"],
            "supports": {
                "chat_completions": True,
                "chat_completions_streaming": True,
                "memory_used_bytes": True,
            },
            "test_models": {
                "llm": "Qwen3.5-0.8B-Loom",
            },
            "chat_extra_body": {"enable_thinking": False},
        },
        "sglang": {
            "backends": ["rocm"],
            "supports": {
                "chat_completions": True,
                "chat_completions_streaming": True,
                "chat_completions_async": True,
                "completions": True,
                "completions_streaming": True,
                "completions_async": True,
                "responses_api": True,
                "responses_api_streaming": True,
                "stop_parameter": True,
                # Linux samples only the launched process, and SGLang holds the
                # model in its scheduler child.
                "memory_used_bytes": False,
            },
            "test_models": {
                "llm": "Qwen3.5-0.8B-SGLang",
            },
            "chat_extra_body": {"chat_template_kwargs": {"enable_thinking": False}},
            "responses_extra_body": {
                "chat_template_kwargs": {"enable_thinking": False}
            },
            # The checkpoint ships no generation_config.json, so SGLang samples raw
            # completions at temperature 1.0 and about one in twenty ends at once.
            "completions_extra_body": {"temperature": 0},
        },
        # The fork serves llama-server's surface for chat models only. Its models
        # reason, so thinking is turned off for the run as for ds4 below.
        "rocmfpx": {
            "backends": ["rocm"],
            "supports": {
                "chat_completions": True,
                "chat_completions_streaming": True,
                "chat_completions_async": True,
                "completions": True,
                "completions_streaming": True,
                "completions_async": True,
                "responses_api": True,
                "responses_api_streaming": True,
                "tool_calls": True,
                "tool_calls_streaming": True,
                "multi_model": True,
                "stop_parameter": True,
                "slots": True,
                "tokenize": True,
                "static_max_context_window": True,
            },
            "test_models": {
                "llm": "Qwen3.8-27B-ROCmFP4-STRIX-MTP",
            },
            "chat_extra_body": {"enable_thinking": False},
            "responses_extra_body": {"reasoning": {"effort": "none"}},
        },
        "halogen": {
            "backends": ["rocm"],
            "supports": {
                "chat_completions": True,
                "chat_completions_streaming": True,
                "chat_completions_async": True,
                "completions": True,
                "completions_streaming": True,
                "completions_async": True,
                "responses_api": True,
                "responses_api_streaming": True,
                "tool_calls": True,
                "tool_calls_streaming": True,
                "host_exclusive": True,
                "stop_parameter": True,
                "static_max_context_window": True,
            },
            "test_models": {
                "llm": "Qwen4-35B-A3B-Halogen",
            },
            "chat_extra_body": {"enable_thinking": False},
            "responses_extra_body": {"reasoning": {"effort": "none"}},
        },
        # gufo serves its own OpenAI-compatible surface: no slots or tokenize.
        "gufo": {
            "backends": ["rocm"],
            "supports": {
                "chat_completions": True,
                "chat_completions_streaming": True,
                "chat_completions_async": True,
                "completions": True,
                "completions_streaming": True,
                "completions_async": True,
                "responses_api": True,
                "responses_api_streaming": True,
                "tool_calls": True,
                "tool_calls_streaming": True,
                "multi_model": True,
                "stop_parameter": True,
                "static_max_context_window": True,
                "reranking": True,
            },
            "test_models": {
                "llm": "Qwen3.8-27B-Gufo",
                "reranking": "Qwen3-Reranker-0.6B-Gufo",
            },
            "chat_extra_body": {"enable_thinking": False},
            "responses_extra_body": {"reasoning": {"effort": "none"}},
        },
        # A reasoning model, with thinking turned off for the run: the tests'
        # small token budgets would otherwise land entirely in reasoning.
        "ds4": {
            "backends": ["rocm"],
            "supports": {
                "chat_completions": True,
                "chat_completions_streaming": True,
                "chat_completions_async": True,
                "completions": True,
                "completions_streaming": True,
                "completions_async": True,
                "responses_api": True,
                "responses_api_streaming": True,
                "tool_calls": True,
                "tool_calls_streaming": True,
                "multi_model": True,
                "stop_parameter": True,
                "static_max_context_window": False,
            },
            "test_models": {
                "llm": "DeepSeek-V4-Flash-Vision-IQ2XXS-DS4",
            },
            "chat_extra_body": {"enable_thinking": False},
            "responses_extra_body": {"reasoning": {"effort": "none"}},
        },
        "ryzenai": {
            "backends": ["npu"],
            "supports": {
                "chat_completions": True,
                "chat_completions_streaming": True,
                "chat_completions_async": True,
                "completions": True,
                "completions_streaming": True,
                "completions_async": True,
                "responses_api": False,
                "responses_api_streaming": False,
                "embeddings": False,
                "embeddings_batch": False,
                "reranking": False,
                "tool_calls": True,
                "tool_calls_streaming": True,
                "multi_model": True,
                "stop_parameter": True,
                "echo_parameter": False,
                "generation_parameters": False,
                "slots": False,
                "static_max_context_window": False,
            },
            "test_models": {
                "llm": "Llama-3.2-1B-Instruct-NPU",
                "llm_npu": "Llama-3.2-1B-Instruct-NPU",
                "tool_calling": "Llama-3.2-1B-Instruct-NPU",
            },
        },
        "flm": {
            "backends": ["npu"],
            "supports": {
                "chat_completions": True,
                "chat_completions_streaming": True,
                "chat_completions_async": False,
                "completions": True,
                "completions_streaming": True,
                "completions_async": False,
                "responses_api": False,
                "responses_api_streaming": False,
                "embeddings": True,
                "embeddings_batch": False,
                "reranking": False,
                "tool_calls": True,
                "tool_calls_streaming": True,
                "multi_model": False,
                "stop_parameter": False,
                "echo_parameter": False,
                "generation_parameters": False,
                "slots": False,
                "static_max_context_window": True,
                "memory_used_bytes": True,
                "imported_model_folder": True,
            },
            "test_models": {
                "llm": "llama3.2-1b-FLM",
                "tool_calling": "qwen3-it-4b-FLM",
                "embedding": "embed-gemma-300m-FLM",
            },
        },
    },
    "whisper": {
        "whispercpp": {
            "backends": ["cpu", "npu", "vulkan", "metal"],
            "supports": {
                "transcription": True,
                "transcription_with_language": True,
                "rai_cache": True,
                "realtime_websocket": True,
            },
            "test_models": {
                "audio": "Whisper-Tiny",
            },
        },
        "flm": {
            "backends": ["npu"],
            "supports": {
                "transcription": True,
                "transcription_with_language": True,
                "rai_cache": False,
                "realtime_websocket": True,
            },
            "test_models": {
                "audio": "whisper-v3-turbo-FLM",
            },
        },
        "moonshine": {
            "backends": ["cpu"],
            "supports": {
                "transcription": True,
                # English-only checkpoints; the language param is ignored
                "transcription_with_language": False,
                "rai_cache": False,
                "realtime_websocket": True,
            },
            "test_models": {
                "audio": "Moonshine-Tiny-Streaming",
            },
        },
    },
    "stable_diffusion": {
        "sd-cpp": {
            "backends": ["cpu", "vulkan", "metal"],
            "supports": {
                "image_generation": True,
                "image_generation_b64": True,
            },
            "test_models": {
                "image": "SD-Turbo",
            },
        },
        "thenoise": {
            "backends": ["rocm", "cuda"],
            "supports": {
                "image_generation": True,
                "image_generation_b64": True,
            },
            "test_models": {
                "image": "Anima-Turbo",
            },
        },
    },
    "audio_generation": {
        "thinksound": {
            "backends": ["vulkan", "rocm", "cuda"],
            "supports": {
                "audio_generation": True,
            },
            "test_models": {
                "audio_generation": "ThinkSound-SFX",
            },
        },
        "acestep": {
            "backends": ["vulkan", "rocm", "cuda"],
            "supports": {
                "audio_generation": True,
            },
            "test_models": {
                "audio_generation": "ACE-Step-Music",
            },
        },
        "openmoss": {
            "backends": ["vulkan", "cuda"],
            # Keep the duplicate backend's flat fallback a superset of its TTS
            # entry because _build_flat_capabilities() intentionally keeps the
            # first modality occurrence for duplicate backend names.
            "supports": {
                "audio_generation": True,
                "pcm_audio_generation": True,
                "tts": True,
                "voice_cloning": True,
                "voice_design": True,
            },
            "test_models": {
                "audio_generation": "MOSS-SoundEffect",
                "tts": "OpenMOSS-TTS",
            },
        },
    },
    "video": {
        "sdcpp": {
            "backends": ["vulkan", "rocm", "cuda"],
            "supports": {
                "video_generation": True,
            },
            "test_models": {
                "video": "Wan2.1-T2V-1.3B",
            },
        },
    },
    "model3d": {
        "thenoise": {
            "backends": ["rocm", "cuda"],
            "supports": {
                "model_3d_generation": True,
            },
            "test_models": {
                "model3d": "Hunyuan3D-2.1",
            },
        },
        "trellis": {
            "backends": ["vulkan", "rocm", "cuda"],
            "supports": {
                "model_3d_generation": True,
            },
            "test_models": {
                "model3d": "TRELLIS-3D",
            },
        },
    },
    "classification": {
        "onnxruntime": {
            "backends": ["cpu"],
            "supports": {
                "classify": True,
            },
            "test_models": {
                "classification": "Phishing-Email-Detection-ONNX",
                "zero_shot_classification": "LFM2.5-Encoder-350M-Prompt-Router-ONNX",
            },
        },
    },
    # SystemOne decision models: a model that deploys as classification and
    # answers /v1/systemone (llama.cpp b11361 or later, or FLM's d3 models).
    "systemone": {
        "llamacpp": {
            "backends": ["cpu", "vulkan", "rocm", "metal"],
            "supports": {
                "systemone": True,
                "classify_labels": True,
                "laya_decision_type": True,
            },
            "test_models": {
                "systemone": "Laya-GGUF",
                "systemone_router": "Laya-GGUF",
                "llm": "Tiny-Test-Model-GGUF",
                "llm_capable": "Qwen3-0.6B-GGUF",
            },
        },
        # d3 decision models on the NPU (`flm serve --decision`, FLM 1.0.11 or
        # later).
        "flm": {
            "backends": ["npu"],
            "supports": {
                "systemone": True,
                "classify_labels": True,
                "laya_decision_type": False,
            },
            "test_models": {
                "systemone": "d3-lite-FLM",
                "systemone_router": "d3-lite-FLM",
                "llm": "llama3.2-1b-FLM",
                "llm_capable": "qwen3-1.7b-FLM",
            },
        },
    },
    "tts": {
        "openmoss": {
            "backends": ["vulkan", "cuda"],
            "supports": {
                "tts": True,
                "voice_cloning": True,
                "voice_design": True,
            },
            # Integrated voice design is exercised through the speech model. Keep
            # the legacy standalone id for compatibility until the GUI migration
            # removes MOSS-VoiceGen in its own PR.
            "test_models": {
                "tts": "OpenMOSS-TTS",
                "tts_design": "MOSS-VoiceGen",
            },
        },
    },
    "omni": {
        # Omni "collection" models run a server-side tool-calling loop. The
        # wrapped server here is the collection's chat (planner) component,
        # which is llamacpp — so --backend selects the llamacpp backend.
        "llamacpp": {
            "backends": ["vulkan", "rocm", "cpu", "metal"],
            "supports": {
                "collection_chat": True,
                "collection_chat_streaming": True,
            },
            "test_models": {
                "omni": "LMX-Omni-5.5B-Lite",
            },
        },
    },
}


# =============================================================================
# Backward-compatible flat alias
# =============================================================================
# Builds WRAPPED_SERVER_CAPABILITIES from CAPABILITIES by collecting all
# backend names across modalities. First occurrence wins for duplicates
# (e.g., "flm" appears in both "llm" and "whisper" — the "llm" one is used).


def _build_flat_capabilities():
    flat = {}
    for _modality, backends in CAPABILITIES.items():
        for backend_name, backend_caps in backends.items():
            if backend_name not in flat:
                flat[backend_name] = backend_caps
    return flat


WRAPPED_SERVER_CAPABILITIES = _build_flat_capabilities()


def get_all_wrapped_server_names():
    """Get all known wrapped server names across all modalities."""
    names = set()
    for backends in CAPABILITIES.values():
        names.update(backends.keys())
    return names


def get_wrapped_servers_for_modality(modality: str):
    """Get the set of valid wrapped server names for a given modality."""
    if modality not in CAPABILITIES:
        raise ValueError(f"Unknown modality: {modality}")
    return set(CAPABILITIES[modality].keys())


def get_capabilities(wrapped_server: str = None, modality: str = None):
    """
    Get the capability dict for the given wrapped server.
    If wrapped_server is None, uses the current global config.
    If modality is provided, looks up CAPABILITIES[modality][wrapped_server].
    Otherwise falls back to the flat WRAPPED_SERVER_CAPABILITIES.
    """
    if wrapped_server is None:
        wrapped_server = _current_wrapped_server
    if modality is None:
        modality = _current_modality

    if wrapped_server is None:
        raise ValueError("No wrapped server specified and no global config set")

    # Modality-specific lookup (unambiguous for backends like "flm")
    if modality and modality in CAPABILITIES:
        modality_backends = CAPABILITIES[modality]
        if wrapped_server in modality_backends:
            return modality_backends[wrapped_server]
        raise ValueError(
            f"Unknown wrapped server '{wrapped_server}' for modality '{modality}'"
        )

    # Flat fallback
    if wrapped_server not in WRAPPED_SERVER_CAPABILITIES:
        raise ValueError(f"Unknown wrapped server: {wrapped_server}")

    return WRAPPED_SERVER_CAPABILITIES[wrapped_server]


def supports(feature: str, wrapped_server: str = None, modality: str = None) -> bool:
    """
    Check if the current (or specified) wrapped server supports a feature.
    """
    caps = get_capabilities(wrapped_server, modality)
    return caps.get("supports", {}).get(feature, False)


def get_test_model(
    model_type: str,
    wrapped_server: str = None,
    backend: str = None,
    modality: str = None,
) -> str:
    """
    Get the appropriate test model for the given type and configuration.

    For ryzenai, model_type can be 'llm' and it will be resolved based on backend
    (e.g., 'llm' with backend='cpu' -> 'llm_cpu')
    """
    if wrapped_server is None:
        wrapped_server = _current_wrapped_server
    if backend is None:
        backend = _current_backend
    if modality is None:
        modality = _current_modality

    caps = get_capabilities(wrapped_server, modality)
    test_models = caps.get("test_models", {})

    # Try backend-specific model first (e.g., llm_npu)
    if backend:
        backend_specific_key = f"{model_type}_{backend}"
        if backend_specific_key in test_models:
            return test_models[backend_specific_key]

    # Fall back to generic model type
    if model_type in test_models:
        return test_models[model_type]

    if model_type == "tool_calling":
        return get_test_model("llm", wrapped_server, backend, modality)

    raise ValueError(
        f"No test model found for type '{model_type}' with wrapped_server='{wrapped_server}', backend='{backend}'"
    )


def get_extra_body(api: str) -> dict:
    """Request fields the current wrapped server needs on every `api` request
    ("chat", "responses" or "completions")."""
    return get_capabilities().get(f"{api}_extra_body", {})


def skip_if_unsupported(feature: str):
    """
    Decorator to skip a test if the current wrapped server doesn't support a feature.

    Usage:
        @skip_if_unsupported("responses_api")
        def test_responses_api(self):
            ...
    """

    def decorator(test_func):
        @wraps(test_func)
        def wrapper(self, *args, **kwargs):
            if not supports(feature):
                wrapped_server = _current_wrapped_server or "unknown"
                self.skipTest(f"Skipping: {feature} not supported by {wrapped_server}")
            return test_func(self, *args, **kwargs)

        return wrapper

    return decorator


def requires_backend(backend: str):
    """
    Decorator to skip a test if not running on the specified backend.

    Usage:
        @requires_backend("rocm")
        def test_rocm_specific_feature(self):
            ...
    """

    def decorator(test_func):
        @wraps(test_func)
        def wrapper(self, *args, **kwargs):
            if _current_backend != backend:
                self.skipTest(f"Skipping: test requires {backend} backend")
            return test_func(self, *args, **kwargs)

        return wrapper

    return decorator


def skip_heavy(test_func):
    """
    Skip a heavy, non-critical test by default to keep CI fast.

    Heavy tests (e.g. slow GPU inference) are disabled unless
    LEMONADE_TEST_HEAVY=1 is set (e.g. on a dedicated runner).

    Usage:
        @skip_heavy
        def test_slow_generation(self):
            ...
    """
    return unittest.skipUnless(
        os.environ.get("LEMONADE_TEST_HEAVY") == "1",
        "Heavy test disabled by default; set LEMONADE_TEST_HEAVY=1 to enable",
    )(test_func)
