# Locus Integration Guide

[Locus](https://github.com/oracle/locus) is an open-source Python SDK for building agents: tools, multi-agent pipelines, and durable runs. This guide shows how to run a Locus agent on a model served by Lemonade Server.

---

## Prerequisites

- [Lemonade Server installed and running](../guide/install/README.md)
- Python 3.11+
- A model pulled via Lemonade (e.g. `lemonade pull Qwen3.5-2B-GGUF`). Agents that call tools need a model with the `tool-calling` label.

---

## Setup

### Step 1: Install Locus

```bash
pip install "locus-sdk[openai]"
```

### Step 2: Point an agent at Lemonade Server

Locus reaches any OpenAI-compatible server through the `openai-compatible:` model prefix. The base URL goes in `model_kwargs`:

```python
from locus.agent import Agent

agent = Agent(
    model="openai-compatible:Qwen3.5-2B-GGUF",  # any model you have pulled
    model_kwargs={
        "base_url": "http://localhost:13305/api/v1",
        "api_key": "lemonade",  # required by the client but unused by Lemonade
    },
)

print(agent.run_sync("What is the capital of France?").text)
```

---

## Example: An Agent with a Tool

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

---

## Local and Cloud Models from One Agent

Models that Lemonade routes to a cloud provider (see [Cloud Offload](../guide/configuration/cloud.md)) appear in the same catalog as local ones, so switching an agent between them is a change of model name:

```python
from locus.agent import Agent

LEMONADE = {"base_url": "http://localhost:13305/api/v1", "api_key": "lemonade"}

local = Agent(model="openai-compatible:Qwen3.5-2B-GGUF", model_kwargs=LEMONADE)
cloud = Agent(model="openai-compatible:fireworks.kimi-k2p5", model_kwargs=LEMONADE)
```

---

## Troubleshooting

| Symptom | Check |
|---|---|
| `ModuleNotFoundError: No module named 'openai'` | Install the extra: `pip install "locus-sdk[openai]"`. |
| The agent answers without calling the tool | The model lacks tool calling. Pick one with the `tool-calling` [label](../api/openai.md#model-labels); `GET /v1/models` lists each model's labels. |
| A warning that no context window is known | Pass `context_window=` to `Agent` with the model's context size. |
