"""Model selection shared by the LLM suite and its CI cache preparation."""

from .capabilities import get_test_model, supports
from .test_models import MULTI_MODEL_SECONDARY, MULTI_MODEL_TERTIARY


def required_llm_models(wrapped_server=None, backend=None):
    def model(kind):
        return get_test_model(kind, wrapped_server, backend, "llm")

    def supported(feature):
        return supports(feature, wrapped_server, "llm")

    models = [model("llm")]
    if supported("tool_calls") or supported("tool_calls_streaming"):
        models.append(model("tool_calling"))
    if supported("embeddings"):
        models.append(model("embedding"))
    if supported("reranking"):
        models.append(model("reranking"))
    if supported("multi_model"):
        models += [MULTI_MODEL_SECONDARY, MULTI_MODEL_TERTIARY]
    if supported("host_exclusive"):
        models.append(MULTI_MODEL_SECONDARY)
    return list(dict.fromkeys(models))
