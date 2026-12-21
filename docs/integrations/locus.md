# Locus

Connect Lemonade to [Locus](https://github.com/oracle/locus), an open-source Python SDK for building agents, to run agents and their tool calls on models that Lemonade Server serves.

## Prerequisites

- Lemonade Server running on `localhost:13305` ([install guide](../guide/install/README.md))
- Python 3.11+
- A model with the `tool-calling` [label](../api/openai.md#model-labels), for example `lemonade pull Qwen3.5-2B-GGUF`

## Setup

1. Install Locus with its OpenAI client:

    ```bash
    pip install "locus-sdk[openai]"
    ```

2. Save this as `agent.py`. The `openai-compatible:` prefix selects any OpenAI-compatible server, and the base URL goes in `model_kwargs`:

    ```python
    from locus.agent import Agent

    agent = Agent(
        model="openai-compatible:Qwen3.5-2B-GGUF",  # any model you have pulled
        model_kwargs={
            "base_url": "http://localhost:13305/api/v1",
            # Any value works unless the server sets LEMONADE_API_KEY; then use that key.
            "api_key": "lemonade",
        },
    )

    print(agent.run_sync("What is the capital of France?").text)
    ```

## Verify

```bash
python agent.py
```

The script prints the model's answer, and `lemonade status` lists `Qwen3.5-2B-GGUF` as `ready`.

## Give the Agent a Tool

```python
from locus.agent import Agent
from locus.tools import tool


@tool
def get_weather(city: str) -> str:
    """Return the current weather for a city."""
    return f"It is 18 C and sunny in {city}."


agent = Agent(
    model="openai-compatible:Qwen3.5-2B-GGUF",
    model_kwargs={
        "base_url": "http://localhost:13305/api/v1",
        "api_key": "lemonade",
    },
    tools=[get_weather],
)

print(agent.run_sync("What is the weather in Paris?").text)
```

## Use Cloud Models and Router Collections

[Cloud-routed models](../guide/configuration/cloud.md) and [router collections](../dev/router-policy.md) are in the same catalog as local models, so an agent moves between them by changing the model name:

```python
from locus.agent import Agent

LEMONADE = {"base_url": "http://localhost:13305/api/v1", "api_key": "lemonade"}

local = Agent(model="openai-compatible:Qwen3.5-2B-GGUF", model_kwargs=LEMONADE)
cloud = Agent(model="openai-compatible:fireworks.kimi-k2p5", model_kwargs=LEMONADE)
routed = Agent(model="openai-compatible:user.My-Router", model_kwargs=LEMONADE)
```

A router rule can match on request `metadata`. Locus sends it through `extra_body`:

```python
from locus.agent import Agent

LEMONADE = {"base_url": "http://localhost:13305/api/v1", "api_key": "lemonade"}

private = Agent(
    model="openai-compatible:user.My-Router",
    model_kwargs={**LEMONADE, "extra_body": {"metadata": {"consent": "denied"}}},
)
```

## Troubleshooting

| Symptom | Check |
|---|---|
| `ModuleNotFoundError: No module named 'openai'` | Install the extra: `pip install "locus-sdk[openai]"`. |
| The agent answers without calling the tool | The model lacks tool calling. Pick one with the `tool-calling` [label](../api/openai.md#model-labels); `GET /v1/models` lists each model's labels. |
| A warning that no context window is known | Pass `context_window=` to `Agent` with the model's context size. |

## See Also

- [Locus documentation](https://github.com/oracle/locus)
- [OpenAI-compatible API](../api/openai.md)
- [Cloud Offload](../guide/configuration/cloud.md)
- [Router Policies](../dev/router-policy.md)
