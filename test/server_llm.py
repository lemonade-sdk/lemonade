"""
LLM, Embedding, and Reranking tests for Lemonade Server.

Consolidates tests from:
- test/server.py (ryzenai-server tests)
- test/server_llamacpp.py (llamacpp tests)
- test/server_multimodel.py (multi-model tests)
- test/server_flm.py (FLM tests)

Tests are decorated with @skip_if_unsupported() to skip features
not supported by the current wrapped server.

Usage:
    python server_llm.py --wrapped-server llamacpp --backend vulkan
    python server_llm.py --wrapped-server llamacpp --backend rocm
    python server_llm.py --wrapped-server ryzenai --backend npu
    python server_llm.py --wrapped-server flm
    python server_llm.py --wrapped-server loom --backend hrx
"""

import asyncio
import glob
import os
import sys
import time
import requests
import numpy as np
from concurrent.futures import ThreadPoolExecutor
import threading

from utils.server_base import (
    ServerTestBase,
    _auth_headers,
    run_server_tests,
    load_model,
    pull_model_with_retry,
    set_server_config,
    OpenAI,
    AsyncOpenAI,
    httpx,
)
from utils.capabilities import (
    skip_if_unsupported,
    get_extra_body,
    get_test_model,
    get_capabilities,
    get_current_config,
    supports,
)
from utils.test_models import (
    PORT,
    STANDARD_MESSAGES,
    RESPONSES_MESSAGES,
    SIMPLE_MESSAGES,
    TEST_PROMPT,
    SAMPLE_TOOL,
    TOOL_CALLING_CTX_SIZE,
    MULTI_MODEL_SECONDARY,
    MULTI_MODEL_TERTIARY,
    TIMEOUT_MODEL_OPERATION,
    TIMEOUT_DEFAULT,
)


def _linux_gpu_memory_measurable():
    """On Linux, memory_used_bytes is null when the backend opens a GPU whose
    driver is neither amdgpu nor NVIDIA (e.g. Intel i915/xe). True elsewhere."""
    if not sys.platform.startswith("linux"):
        return True
    drivers = {
        os.path.basename(os.path.realpath(path))
        for path in glob.glob("/sys/class/drm/*/device/driver")
    }
    return drivers <= {"amdgpu", "nvidia"}


class LLMTests(ServerTestBase):
    """
    Tests for LLM inference, embeddings, and reranking.

    Each test is decorated with @skip_if_unsupported() to skip
    features not supported by the current wrapped server.
    """

    # Enable multi-model support (2 of each type) — translated to /internal/set
    additional_server_args = ["--max-loaded-models", "2"]

    @classmethod
    def setUpClass(cls):
        """Verify server, apply multi-model config, and pre-pull the test models."""
        super().setUpClass()
        for model in cls._required_models():
            print(f"\n[SETUP] Ensuring {model} is pulled...")
            pull_model_with_retry(model)
            print(f"[SETUP] {model} is ready")

    @staticmethod
    def _required_models():
        models = [get_test_model("llm")]
        if supports("tool_calls") or supports("tool_calls_streaming"):
            models.append(get_test_model("tool_calling"))
        if supports("embeddings"):
            models.append(get_test_model("embedding"))
        if supports("reranking"):
            models.append(get_test_model("reranking"))
        if supports("multi_model"):
            models += [MULTI_MODEL_SECONDARY, MULTI_MODEL_TERTIARY]
        if supports("host_exclusive"):
            models.append(MULTI_MODEL_SECONDARY)
        return list(dict.fromkeys(models))

    @skip_if_unsupported("static_max_context_window")
    def test_000_model_info_includes_max_context_window(self):
        """Downloaded GGUF and installed FLM text models expose static context metadata."""
        model = self.get_test_model("llm")
        headers = {}
        api_key = os.environ.get("LEMONADE_API_KEY")
        if api_key:
            headers["Authorization"] = f"Bearer {api_key}"

        response = requests.get(
            f"{self.base_url}/models/{model}",
            headers=headers,
            timeout=TIMEOUT_DEFAULT,
        )
        response.raise_for_status()
        data = response.json()

        if not data.get("downloaded", False):
            pull_response = requests.post(
                f"{self.base_url}/pull",
                json={"model_name": model, "stream": False},
                headers=headers,
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            pull_response.raise_for_status()

            response = requests.get(
                f"{self.base_url}/models/{model}",
                headers=headers,
                timeout=TIMEOUT_DEFAULT,
            )
            response.raise_for_status()
            data = response.json()

        self.assertIn("max_context_window", data)
        self.assertIsInstance(data["max_context_window"], int)
        self.assertGreater(data["max_context_window"], 0)

    # =========================================================================
    # CHAT COMPLETIONS TESTS
    # =========================================================================

    @skip_if_unsupported("chat_completions")
    def test_001_chat_completions_non_streaming(self):
        """Test non-streaming chat completion."""
        client = self.get_openai_client()
        model = self.get_test_model("llm")

        completion = client.chat.completions.create(
            model=model,
            messages=self.messages,
            max_completion_tokens=10,
            stream=False,
            extra_body=get_extra_body("chat"),
        )

        print(f"Response: {completion.choices[0].message.content}")
        self.assertGreater(
            len(completion.choices[0].message.content),
            5,
            "Response should have content",
        )

        # Check usage fields
        self.assertGreater(completion.usage.prompt_tokens, 0)
        self.assertGreater(completion.usage.completion_tokens, 0)
        self.assertGreater(completion.usage.total_tokens, 0)
        self.assertEqual(
            completion.usage.total_tokens,
            completion.usage.prompt_tokens + completion.usage.completion_tokens,
        )

        if get_current_config()[0] in {
            "llamacpp",
            "llamacpp-hrx",
            "gufo",
            "loom",
            "sglang",
            "vllm",
        }:
            context = getattr(completion, "x_lemonade_context", None)
            self.assertIsInstance(context, dict)
            self.assertEqual(
                context["last_prompt_tokens"], completion.usage.prompt_tokens
            )
            self.assertIsNone(getattr(completion, "__verbose", None))

    @skip_if_unsupported("chat_completions")
    def test_001b_chat_completions_concurrent_requests(self):
        """Test simultaneous non-streaming chat completion requests."""
        model = self.get_test_model("llm")
        concurrency = 5
        barrier = threading.Barrier(concurrency)

        headers = {}
        api_key = os.environ.get("LEMONADE_API_KEY")
        if api_key:
            headers["Authorization"] = f"Bearer {api_key}"

        load_response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": model},
            headers=headers,
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        load_response.raise_for_status()

        def make_request(index):
            # Release all workers at approximately the same time.
            barrier.wait(timeout=TIMEOUT_DEFAULT)

            response = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": model,
                    "messages": [
                        {
                            "role": "user",
                            "content": f"Reply briefly to request {index}.",
                        }
                    ],
                    "max_tokens": 8,
                    "stream": False,
                    **get_extra_body("chat"),
                },
                headers=headers,
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            response.raise_for_status()

            return index, response.json()

        with ThreadPoolExecutor(max_workers=concurrency) as executor:
            futures = [
                executor.submit(make_request, index) for index in range(concurrency)
            ]
            results = [future.result() for future in futures]

        self.assertEqual(len(results), concurrency)

        for index, payload in results:
            self.assertNotIn(
                "error",
                payload,
                f"Concurrent request {index} returned an error: {payload}",
            )
            self.assertIn(
                "choices",
                payload,
                f"Concurrent request {index} returned no choices: {payload}",
            )
            self.assertGreater(
                len(payload["choices"]),
                0,
                f"Concurrent request {index} returned an empty choices list",
            )

            message = payload["choices"][0].get("message", {})
            content = message.get("content", "")

            self.assertTrue(
                content.strip(),
                f"Concurrent request {index} returned empty content",
            )

    @skip_if_unsupported("chat_completions_streaming")
    def test_002_chat_completions_streaming(self):
        """Test streaming chat completion."""
        client = self.get_openai_client()
        model = self.get_test_model("llm")

        stream = client.chat.completions.create(
            model=model,
            messages=self.messages,
            stream=True,
            max_completion_tokens=10,
            extra_body=get_extra_body("chat"),
        )

        complete_response = ""
        chunk_count = 0
        expect_context = get_current_config()[0] in {
            "llamacpp",
            "gufo",
            "loom",
            "sglang",
            "vllm",
        }
        final_context = None
        for chunk in stream:
            context = getattr(chunk, "x_lemonade_context", None)
            if expect_context:
                self.assertIsNone(getattr(chunk, "__verbose", None))
                if chunk.choices and chunk.choices[0].finish_reason is not None:
                    self.assertIsInstance(context, dict)
                    self.assertGreater(context["last_prompt_tokens"], 0)
                    final_context = context
                else:
                    self.assertIsNone(context)
                if chunk.usage is not None and final_context is not None:
                    self.assertEqual(
                        final_context["last_prompt_tokens"], chunk.usage.prompt_tokens
                    )
            if (
                chunk.choices
                and chunk.choices[0].delta
                and chunk.choices[0].delta.content is not None
            ):
                complete_response += chunk.choices[0].delta.content
                print(chunk.choices[0].delta.content, end="")
                chunk_count += 1

        if expect_context:
            self.assertIsNotNone(final_context)

        print()  # newline after streaming output
        self.assertGreater(
            chunk_count, 2, f"Should have multiple chunks, got {chunk_count}"
        )
        self.assertGreater(len(complete_response), 0, "Response should have content")

    @skip_if_unsupported("chat_completions_async")
    def test_003_chat_completions_streaming_async(self):
        """Test async streaming chat completion."""

        async def _run():
            client = self.get_async_openai_client()
            model = self.get_test_model("llm")

            stream = await client.chat.completions.create(
                model=model,
                messages=self.messages,
                stream=True,
                max_completion_tokens=10,
                extra_body=get_extra_body("chat"),
            )

            complete_response = ""
            chunk_count = 0
            async for chunk in stream:
                if (
                    chunk.choices
                    and chunk.choices[0].delta
                    and chunk.choices[0].delta.content is not None
                ):
                    complete_response += chunk.choices[0].delta.content
                    print(chunk.choices[0].delta.content, end="")
                    chunk_count += 1

            print()
            self.assertGreater(chunk_count, 2)
            self.assertGreater(len(complete_response), 0)

        asyncio.run(_run())

    # =========================================================================
    # COMPLETIONS TESTS
    # =========================================================================

    @skip_if_unsupported("completions")
    def test_004_completions_non_streaming(self):
        """Test non-streaming completions endpoint."""
        client = self.get_openai_client()
        model = self.get_test_model("llm")

        completion = client.completions.create(
            model=model,
            prompt=TEST_PROMPT,
            stream=False,
            max_tokens=10,
            extra_body=get_extra_body("completions"),
        )

        print(f"Response: {completion.choices[0].text}")
        self.assertGreater(len(completion.choices[0].text), 0)

        # Check usage fields
        self.assertGreater(completion.usage.prompt_tokens, 0)
        self.assertGreater(completion.usage.completion_tokens, 0)
        self.assertGreater(completion.usage.total_tokens, 0)

    @skip_if_unsupported("completions_streaming")
    def test_005_completions_streaming(self):
        """Test streaming completions endpoint."""
        client = self.get_openai_client()
        model = self.get_test_model("llm")

        stream = client.completions.create(
            model=model,
            prompt=TEST_PROMPT,
            stream=True,
            max_tokens=10,
            extra_body=get_extra_body("completions"),
        )

        complete_response = ""
        chunk_count = 0
        for chunk in stream:
            if chunk.choices and chunk.choices[0].text is not None:
                complete_response += chunk.choices[0].text
                print(chunk.choices[0].text, end="")
                chunk_count += 1

        print()
        self.assertGreater(chunk_count, 2)
        self.assertGreater(len(complete_response), 0)

    @skip_if_unsupported("completions_async")
    def test_006_completions_streaming_async(self):
        """Test async streaming completions endpoint."""

        async def _run():
            client = self.get_async_openai_client()
            model = self.get_test_model("llm")

            stream = await client.completions.create(
                model=model,
                prompt=TEST_PROMPT,
                stream=True,
                max_tokens=10,
                extra_body=get_extra_body("completions"),
            )

            complete_response = ""
            chunk_count = 0
            async for chunk in stream:
                if chunk.choices and chunk.choices[0].text is not None:
                    complete_response += chunk.choices[0].text
                    print(chunk.choices[0].text, end="")
                    chunk_count += 1

            print()
            self.assertGreater(chunk_count, 2)
            self.assertGreater(len(complete_response), 0)

        asyncio.run(_run())

    # =========================================================================
    # RESPONSES API TESTS
    # =========================================================================

    @skip_if_unsupported("responses_api")
    def test_007_responses_api(self):
        """Test the Responses API endpoint."""
        client = self.get_openai_client()
        model = self.get_test_model("llm")

        response = client.responses.create(
            model=model,
            input=RESPONSES_MESSAGES,
            stream=False,
            temperature=0.0,
            max_output_tokens=10,
            extra_body=get_extra_body("responses"),
        )

        print(f"Response: {response.output[0].content[0].text}")
        self.assertGreater(len(response.output[0].content[0].text), 0)

        # Non-streaming Responses requests record telemetry like chat does.
        stats = requests.get(f"{self.base_url}/stats", timeout=TIMEOUT_DEFAULT).json()
        self.assertGreater(
            stats.get("input_tokens", 0),
            0,
            f"responses request did not record telemetry: {stats}",
        )
        self.assertGreater(stats.get("output_tokens", 0), 0)
        self.assertIn("cache_tokens", stats)

    @skip_if_unsupported("responses_api_streaming")
    def test_008_responses_api_streaming(self):
        """Test the Responses API endpoint with streaming."""
        client = self.get_openai_client()
        model = self.get_test_model("llm")

        stream = client.responses.create(
            model=model,
            input=RESPONSES_MESSAGES,
            stream=True,
            temperature=0.0,
            max_output_tokens=10,
            extra_body=get_extra_body("responses"),
        )

        complete_response = ""
        event_count = 0
        last_event_type = ""

        for event in stream:
            if event_count == 0:
                self.assertEqual(
                    event.type,
                    "response.created",
                    f"Expected first event to be response.created, got {event.type}",
                )
            elif event.type == "response.output_text.delta":
                complete_response += event.delta
                print(event.delta, end="")
            # A response cut off by max_output_tokens ends as incomplete.
            elif event.type in ("response.completed", "response.incomplete"):
                self.assertEqual(
                    event.response.output_text,
                    complete_response,
                    "Complete response should match streamed response",
                )
                if event.type == "response.incomplete":
                    # ds4-server names the reason max_tokens instead of OpenAI's
                    # max_output_tokens.
                    self.assertIn(
                        event.response.incomplete_details.reason,
                        ("max_output_tokens", "max_tokens"),
                    )

            event_count += 1
            last_event_type = event.type

        print()
        self.assertIn(last_event_type, ("response.completed", "response.incomplete"))
        self.assertGreater(len(complete_response), 0)

    # =========================================================================
    # PARAMETER TESTS
    # =========================================================================

    @skip_if_unsupported("stop_parameter")
    def test_009_completions_with_stop(self):
        """Test completions with stop parameter."""
        client = self.get_openai_client()
        model = self.get_test_model("llm")

        completion = client.completions.create(
            model=model,
            prompt="Just say 'I am Joe and I like apples'. Here we go: 'I am Joe and",
            stop=["apples"],
            max_tokens=10,
            extra_body=get_extra_body("completions"),
        )

        print(f"Response: {completion.choices[0].text}")
        self.assertGreater(len(completion.choices[0].text), 2)
        self.assertNotIn("apples", completion.choices[0].text)

    @skip_if_unsupported("stop_parameter")
    def test_010_chat_completions_with_stop(self):
        """Test chat completions with stop parameter."""
        client = self.get_openai_client()
        model = self.get_test_model("llm")

        # Ask for a numbered list - stop on "2" to get just the first item
        messages = [
            {"role": "user", "content": "List 5 colors, one per line, numbered 1-5."},
        ]

        completion = client.chat.completions.create(
            model=model,
            messages=messages,
            stop=["2."],  # Stop before the second item
            max_completion_tokens=50,
            extra_body=get_extra_body("chat"),
        )

        response = completion.choices[0].message.content
        print(f"Response: {response}")

        # Should have some content (at least "1. <color>")
        self.assertGreater(len(response), 2)
        # Should not contain "2." since we stopped there
        self.assertNotIn("2.", response)

    @skip_if_unsupported("echo_parameter")
    def test_011_completions_with_echo(self):
        """Test completions with echo parameter."""
        client = self.get_openai_client()
        model = self.get_test_model("llm")

        prompt = "Hello, how are you?"
        completion = client.completions.create(
            model=model,
            prompt=prompt,
            echo=True,
            max_tokens=10,
            extra_body=get_extra_body("completions"),
        )

        print(f"Response: {completion.choices[0].text}")
        self.assertTrue(
            completion.choices[0].text.startswith(prompt),
            "Response should start with prompt when echo=True",
        )
        self.assertGreater(len(completion.choices[0].text), len(prompt))

    # =========================================================================
    # TOOL CALLS TESTS
    # =========================================================================

    @skip_if_unsupported("tool_calls")
    def test_012_chat_completions_with_tool_calls(self):
        """Test chat completions with tool calls."""
        client = self.get_openai_client()
        model = self.get_test_model("tool_calling")
        response = load_model(model, ctx_size=TOOL_CALLING_CTX_SIZE)
        self.assertEqual(response.status_code, 200, response.text)

        completion = client.chat.completions.create(
            model=model,
            messages=[
                {
                    "role": "user",
                    "content": "Run the calculator_calculate tool with expression set to 1+1",
                }
            ],
            tools=[SAMPLE_TOOL],
            temperature=0.0,
            max_completion_tokens=100,
            extra_body=get_extra_body("chat"),
        )

        message = completion.choices[0].message
        tool_calls = getattr(message, "tool_calls", None)
        self.assertIsNotNone(
            tool_calls,
            f"Response should have tool_calls; content was {message.content!r}",
        )
        self.assertEqual(len(tool_calls), 1)

    @skip_if_unsupported("tool_calls_streaming")
    def test_013_chat_completions_with_tool_calls_streaming(self):
        """Test streaming chat completions with tool calls."""
        client = self.get_openai_client()
        model = self.get_test_model("tool_calling")
        response = load_model(model, ctx_size=TOOL_CALLING_CTX_SIZE)
        self.assertEqual(response.status_code, 200, response.text)

        stream = client.chat.completions.create(
            model=model,
            messages=[
                {
                    "role": "user",
                    "content": "Run the calculator_calculate tool with expression set to 1+1",
                }
            ],
            tools=[SAMPLE_TOOL],
            temperature=0.0,
            max_completion_tokens=100,
            extra_body=get_extra_body("chat"),
            stream=True,
        )

        tool_call_count = 0
        for chunk in stream:
            delta = (
                chunk.choices[0].delta
                if chunk.choices and len(chunk.choices) > 0
                else None
            )
            if delta and delta.tool_calls:
                for tool_call in delta.tool_calls:
                    print(tool_call)
                    tool_call_count += 1

        self.assertGreater(tool_call_count, 0, "Should receive tool call chunks")

    # GENERATION PARAMETERS TESTS
    # =========================================================================

    @skip_if_unsupported("generation_parameters")
    def test_014_generation_parameters(self):
        """Test that generation parameters affect output."""
        client = self.get_openai_client()
        model = self.get_test_model("llm")

        test_prompt = "The weather is sunny and"
        test_messages = [{"role": "user", "content": test_prompt}]
        max_tokens = 15

        base_params = {
            "temperature": 0.7,
            "top_p": 0.9,
            "repeat_penalty": 1.1,
            "top_k": 40,
        }

        param_variants = {
            "temperature": 0.1,
            "top_p": 0.1,
            "repeat_penalty": 2.0,
            "top_k": 1,
        }

        def make_request(**params):
            extra_body = {
                "repeat_penalty": params.get(
                    "repeat_penalty", base_params["repeat_penalty"]
                ),
                "top_k": params.get("top_k", base_params["top_k"]),
            }
            response = client.chat.completions.create(
                model=model,
                messages=test_messages,
                max_completion_tokens=max_tokens,
                temperature=params.get("temperature", base_params["temperature"]),
                top_p=params.get("top_p", base_params["top_p"]),
                extra_body=extra_body,
            )
            return response.choices[0].message.content

        # Test identical params produce identical outputs
        response1 = make_request(**base_params)
        response2 = make_request(**base_params)

        print(f"Identical params 1: {response1}")
        print(f"Identical params 2: {response2}")

        self.assertEqual(
            response1,
            response2,
            "Identical parameters should produce identical outputs",
        )

        # Test that changing params produces different outputs
        for param_name, variant_value in param_variants.items():
            modified_params = base_params.copy()
            modified_params[param_name] = variant_value

            response_modified = make_request(**modified_params)
            print(f"Modified {param_name}: {response_modified}")

            self.assertNotEqual(
                response_modified,
                response1,
                f"Different {param_name} should produce different outputs",
            )

    @skip_if_unsupported("imported_model_folder")
    def test_014b_imported_model_folder(self):
        """A model folder in extra_models_dir runs once its family is named."""
        installed = self.get_test_model("llm")
        pull_model_with_retry(installed)
        response = requests.get(
            f"{self.base_url}/models/{installed}/files?include_paths=true",
            headers=_auth_headers(),
            timeout=TIMEOUT_DEFAULT,
        )
        response.raise_for_status()
        folder = next(
            os.path.dirname(file["path"])
            for file in response.json()["files"]
            if file["name"] == "config.json"
        )
        imported = f"extra.{os.path.basename(folder)}"

        config = requests.get(
            f"http://localhost:{PORT}/internal/config",
            headers=_auth_headers(),
            timeout=TIMEOUT_DEFAULT,
        )
        config.raise_for_status()
        prior_dir = config.json().get("extra_models_dir", "")
        set_server_config({"extra_models_dir": os.path.dirname(folder)})
        try:
            refused = load_model(imported)
            self.assertNotEqual(refused.status_code, 200)
            self.assertIn("--family", refused.text)

            refused = load_model(imported, flm_args="--family not-a-family")
            self.assertNotEqual(refused.status_code, 200)
            self.assertIn("not-a-family", refused.text)

            loaded = load_model(
                imported,
                flm_args=f"--family llama3 --xclbin-folder {os.path.basename(folder)}",
            )
            self.assertEqual(loaded.status_code, 200, loaded.text)

            completion = self.get_openai_client().chat.completions.create(
                model=imported,
                messages=SIMPLE_MESSAGES,
                max_completion_tokens=20,
            )
            self.assertTrue(completion.choices[0].message.content)

            stream = self.get_openai_client().chat.completions.create(
                model=imported,
                messages=SIMPLE_MESSAGES,
                max_completion_tokens=20,
                stream=True,
            )
            self.assertTrue(
                any(
                    chunk.choices and chunk.choices[0].delta.content for chunk in stream
                )
            )
        finally:
            try:
                requests.post(
                    f"{self.base_url}/unload",
                    json={"model_name": imported},
                    headers=_auth_headers(),
                    timeout=TIMEOUT_DEFAULT,
                )
            finally:
                set_server_config({"extra_models_dir": prior_dir})

    # =========================================================================
    # EMBEDDINGS TESTS
    # =========================================================================

    @skip_if_unsupported("embeddings")
    def test_015_embeddings_single_string(self):
        """Test embeddings with a single string input."""
        client = self.get_openai_client()
        model = self.get_test_model("embedding")

        response = client.embeddings.create(
            input="Hello, how are you today?",
            model=model,
            encoding_format="float",
        )

        self.assertIsNotNone(response.data)
        self.assertEqual(len(response.data), 1)
        self.assertIsNotNone(response.data[0].embedding)
        self.assertGreater(len(response.data[0].embedding), 0)
        print(f"Embedding dimension: {len(response.data[0].embedding)}")

    @skip_if_unsupported("embeddings")
    def test_015b_embeddings_missing_model_returns_400(self):
        """Test embeddings request without model returns a helpful 400 error."""
        headers = {}
        api_key = os.environ.get("LEMONADE_API_KEY")
        if api_key:
            headers["Authorization"] = f"Bearer {api_key}"

        response = requests.post(
            f"{self.base_url}/embeddings",
            json={
                "input": "Hello, how are you today?",
                "encoding_format": "float",
            },
            headers=headers,
            timeout=TIMEOUT_DEFAULT,
        )

        self.assertEqual(response.status_code, 400, response.text)

        error = response.json().get("error")
        self.assertIsInstance(error, dict, response.text)
        self.assertEqual(error.get("type"), "invalid_request_error")
        self.assertEqual(error.get("code"), "missing_argument")
        self.assertIn(
            "missing required argument 'model'",
            error.get("message", "").lower(),
        )

    @skip_if_unsupported("embeddings_batch")
    def test_016_embeddings_array_of_strings(self):
        """Test embeddings with array of strings."""
        client = self.get_openai_client()
        model = self.get_test_model("embedding")

        response = client.embeddings.create(
            input=["Hello world", "How are you?", "This is a test"],
            model=model,
            encoding_format="float",
        )

        self.assertIsNotNone(response.data)
        self.assertEqual(len(response.data), 3)
        for i, embedding in enumerate(response.data):
            self.assertIsNotNone(embedding.embedding)
            self.assertGreater(len(embedding.embedding), 0)
            print(f"Embedding {i+1} dimension: {len(embedding.embedding)}")

    @skip_if_unsupported("embeddings_batch")
    def test_017_embeddings_semantic_similarity(self):
        """Test that semantically similar texts have similar embeddings."""
        client = self.get_openai_client()
        model = self.get_test_model("embedding")

        texts = [
            "The cat sat on the mat",
            "A feline rested on the carpet",
            "Dogs are loyal animals",
            "Python is a programming language",
        ]

        response = client.embeddings.create(
            input=texts,
            model=model,
            encoding_format="float",
        )

        self.assertEqual(len(response.data), 4)

        def cosine_similarity(a, b):
            return np.dot(a, b) / (np.linalg.norm(a) * np.linalg.norm(b))

        emb1 = np.array(response.data[0].embedding)
        emb2 = np.array(response.data[1].embedding)
        emb3 = np.array(response.data[2].embedding)

        sim_12 = cosine_similarity(emb1, emb2)
        sim_13 = cosine_similarity(emb1, emb3)

        print(f"Similarity cat/mat vs feline/carpet: {sim_12:.4f}")
        print(f"Similarity cat/mat vs dogs: {sim_13:.4f}")

        self.assertGreater(
            sim_12,
            sim_13,
            f"Semantic similarity test failed: {sim_12:.4f} <= {sim_13:.4f}",
        )

    # =========================================================================
    # RERANKING TESTS
    # =========================================================================

    @skip_if_unsupported("reranking")
    def test_018_reranking(self):
        """Test document reranking."""
        model = self.get_test_model("reranking")

        query = "A man is eating pasta."
        documents = [
            "A man is eating food.",
            "The girl is carrying a baby.",
            "A man is riding a horse.",
            "A young girl is playing violin.",
            "A man is eating a piece of bread.",
            "A man is eating noodles.",
        ]

        payload = {
            "query": query,
            "documents": documents,
            "model": model,
        }

        response = requests.post(
            f"{self.base_url}/rerank", json=payload, timeout=TIMEOUT_MODEL_OPERATION
        )
        response.raise_for_status()
        result = response.json()

        results = result.get("results", [])
        results.sort(key=lambda x: x.get("relevance_score", 0), reverse=True)

        top_3_indices = [r["index"] for r in results[:3]]
        expected_top_3 = {0, 4, 5}  # Food-related documents
        actual_top_3 = set(top_3_indices)

        print(f"/rerank top 3 indices: {top_3_indices}")
        self.assertEqual(
            actual_top_3,
            expected_top_3,
            f"Expected food-related documents {expected_top_3} in top 3, got {actual_top_3}",
        )

    @skip_if_unsupported("reranking")
    def test_018b_reranking_alias(self):
        """Test that the legacy /reranking alias behaves like /rerank."""
        model = self.get_test_model("reranking")

        query = "A man is eating pasta."
        documents = [
            "A man is eating food.",
            "The girl is carrying a baby.",
            "A man is riding a horse.",
            "A young girl is playing violin.",
            "A man is eating a piece of bread.",
            "A man is eating noodles.",
        ]
        payload = {"query": query, "documents": documents, "model": model}
        expected_top_3 = {0, 4, 5}  # Food-related documents

        response = requests.post(
            f"{self.base_url}/reranking", json=payload, timeout=TIMEOUT_MODEL_OPERATION
        )
        response.raise_for_status()
        result = response.json()

        results = result.get("results", [])
        results.sort(key=lambda x: x.get("relevance_score", 0), reverse=True)

        top_3_indices = [r["index"] for r in results[:3]]
        expected_top_3 = {0, 4, 5}  # Food-related documents
        actual_top_3 = set(top_3_indices)

        print(f"/reranking top 3 indices: {top_3_indices}")
        self.assertEqual(
            actual_top_3,
            expected_top_3,
            f"Expected food-related documents {expected_top_3} in top 3, got {actual_top_3}",
        )

    @skip_if_unsupported("reranking")
    def test_018c_reranker_alias(self):
        """Test that the /reranker alias behaves like /rerank."""
        model = self.get_test_model("reranking")

        query = "A man is eating pasta."
        documents = [
            "A man is eating food.",
            "The girl is carrying a baby.",
            "A man is riding a horse.",
            "A young girl is playing violin.",
            "A man is eating a piece of bread.",
            "A man is eating noodles.",
        ]
        payload = {"query": query, "documents": documents, "model": model}
        expected_top_3 = {0, 4, 5}  # Food-related documents

        response = requests.post(
            f"{self.base_url}/reranker", json=payload, timeout=TIMEOUT_MODEL_OPERATION
        )
        response.raise_for_status()
        result = response.json()

        results = result.get("results", [])
        results.sort(key=lambda x: x.get("relevance_score", 0), reverse=True)

        top_3_indices = [r["index"] for r in results[:3]]
        expected_top_3 = {0, 4, 5}  # Food-related documents
        actual_top_3 = set(top_3_indices)

        print(f"/reranker top 3 indices: {top_3_indices}")
        self.assertEqual(
            actual_top_3,
            expected_top_3,
            f"Expected food-related documents {expected_top_3} in top 3, got {actual_top_3}",
        )

    @skip_if_unsupported("reranking")
    def test_018d_reranking_error_is_not_reported_as_success(self):
        """Test reranking a model that cannot rerank returns an error status."""
        model = self.get_test_model("llm")

        payload = {
            "query": "A man is eating pasta.",
            "documents": ["A man is eating food.", "A man is riding a horse."],
            "model": model,
        }

        response = requests.post(
            f"{self.base_url}/rerank", json=payload, timeout=TIMEOUT_MODEL_OPERATION
        )

        print(
            f"/rerank with {model}: HTTP {response.status_code} {response.text[:200]}"
        )
        self.assertGreaterEqual(response.status_code, 400, response.text)

        error = response.json().get("error")
        self.assertIsInstance(error, dict, response.text)
        self.assertTrue(error.get("message"), response.text)

    # =========================================================================
    # MULTI-MODEL TESTS
    # =========================================================================

    @skip_if_unsupported("multi_model")
    def test_019_multi_model_load(self):
        """Test loading multiple models simultaneously."""
        requests.post(f"{self.base_url}/unload", json={}, timeout=TIMEOUT_DEFAULT)

        model1 = self.get_test_model("llm")
        model2 = MULTI_MODEL_SECONDARY

        # Load first model
        response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": model1},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)

        # Load second model
        response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": model2},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)

        # Check health shows both models loaded
        health_response = requests.get(
            f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(health_response.status_code, 200)
        health_data = health_response.json()

        self.assertIn("all_models_loaded", health_data)
        self.assertEqual(len(health_data["all_models_loaded"]), 2)

        # Verify both models are present
        model_names = {m["model_name"] for m in health_data["all_models_loaded"]}
        self.assertIn(model1, model_names)
        self.assertIn(model2, model_names)

    @skip_if_unsupported("memory_used_bytes")
    def test_019c_memory_used_exceeds_model_size(self):
        """A loaded model's memory_used_bytes exceeds its size on disk."""
        wrapped_server, backend, _ = get_current_config()
        headers = _auth_headers()
        system_info = requests.get(
            f"{self.base_url}/system-info", headers=headers, timeout=TIMEOUT_DEFAULT
        ).json()
        backends = system_info["recipes"][wrapped_server]["backends"]
        if backends.get(backend, {}).get("format") == "container":
            self.skipTest("memory_used_bytes is not measured for container backends")

        model = self.get_test_model("llm")
        response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": model},
            headers=headers,
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)

        info = requests.get(
            f"{self.base_url}/models/{model}", headers=headers, timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(info.status_code, 200, info.text)
        model_bytes = info.json()["size"] * 2**30

        health = requests.get(
            f"{self.base_url}/health", headers=headers, timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(health.status_code, 200, health.text)
        loaded = next(
            m for m in health.json()["all_models_loaded"] if m["model_name"] == model
        )
        used = loaded["memory_used_bytes"]
        if used is None and not _linux_gpu_memory_measurable():
            self.skipTest("memory_used_bytes is not measured on this GPU driver")
        self.assertIsInstance(used, int, loaded)
        self.assertGreater(used, model_bytes, loaded)

    @skip_if_unsupported("host_exclusive")
    def test_019b_host_exclusive(self):
        """A host-exclusive model is never loaded beside another local model."""
        model = self.get_test_model("llm")
        for first, second in (
            (model, MULTI_MODEL_SECONDARY),
            (MULTI_MODEL_SECONDARY, model),
        ):
            requests.post(f"{self.base_url}/unload", json={}, timeout=TIMEOUT_DEFAULT)
            for name in (first, second):
                response = requests.post(
                    f"{self.base_url}/load",
                    json={"model_name": name},
                    timeout=TIMEOUT_MODEL_OPERATION,
                )
                self.assertEqual(response.status_code, 200)

            health_response = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(health_response.status_code, 200)
            loaded = [
                m["model_name"] for m in health_response.json()["all_models_loaded"]
            ]
            self.assertEqual(loaded, [second])

    @skip_if_unsupported("multi_model")
    def test_020_multi_model_unload_specific(self):
        """Test unloading a specific model by name."""
        requests.post(f"{self.base_url}/unload", json={}, timeout=TIMEOUT_DEFAULT)

        model = self.get_test_model("llm")

        # Load a model
        requests.post(
            f"{self.base_url}/load",
            json={"model_name": model},
            timeout=TIMEOUT_MODEL_OPERATION,
        )

        # Unload specific model
        response = requests.post(
            f"{self.base_url}/unload",
            json={"model_name": model},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)

        result = response.json()
        self.assertEqual(result["status"], "success")

    @skip_if_unsupported("multi_model")
    def test_021_lru_eviction(self):
        """Test LRU eviction when loading a third model with max_loaded_models=2."""
        requests.post(f"{self.base_url}/unload", json={}, timeout=TIMEOUT_DEFAULT)

        model1 = self.get_test_model("llm")
        model2 = MULTI_MODEL_SECONDARY
        model3 = MULTI_MODEL_TERTIARY

        def load_model(model_name):
            response = requests.post(
                f"{self.base_url}/load",
                json={"model_name": model_name},
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            response.raise_for_status()
            return response

        # Load first two models (fills the limit)
        load_model(model1)
        time.sleep(1)
        load_model(model2)
        time.sleep(1)

        # Verify both are loaded
        response = requests.get(f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT)
        response.raise_for_status()
        data = response.json()
        self.assertEqual(len(data["all_models_loaded"]), 2)

        # Touch model2 again to make it more recent than model1.
        #
        # Use /load instead of inference here: this test validates LRU bookkeeping,
        # not backend generation. Re-loading an already loaded model updates the
        # router access time without depending on model-specific inference behavior.
        load_model(model2)
        time.sleep(1)

        # Load third model (should evict model1 as it's LRU)
        load_model(model3)
        time.sleep(1)

        # Verify only 2 models loaded and model1 was evicted
        response = requests.get(f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT)
        response.raise_for_status()
        data = response.json()
        self.assertEqual(len(data["all_models_loaded"]), 2)

        model_names = {m["model_name"] for m in data["all_models_loaded"]}
        self.assertIn(model2, model_names)
        self.assertIn(model3, model_names)
        self.assertNotIn(model1, model_names)

    @skip_if_unsupported("multi_model")
    def test_022_unload_all_models(self):
        """Test unloading all models without specifying model_name."""
        requests.post(f"{self.base_url}/unload", json={}, timeout=TIMEOUT_DEFAULT)

        model = self.get_test_model("llm")

        # Load a model
        requests.post(
            f"{self.base_url}/load",
            json={"model_name": model},
            timeout=TIMEOUT_MODEL_OPERATION,
        )

        # Unload all (no model_name parameter)
        response = requests.post(
            f"{self.base_url}/unload", json={}, timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response.status_code, 200)
        result = response.json()
        self.assertEqual(result["status"], "success")

        # Verify all unloaded
        response = requests.get(f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT)
        data = response.json()
        self.assertEqual(len(data["all_models_loaded"]), 0)

    # =========================================================================
    # LLAMA.CPP SPECIFIC TESTS
    # =========================================================================

    @skip_if_unsupported("slots")
    def test_023_slots(self):
        """Test the /api/v1/slots endpoint for llamacpp backend."""
        # First ensure a model is loaded
        model = self.get_test_model("llm")

        # Load the model
        load_response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": model},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(load_response.status_code, 200)

        # Test the slots endpoint
        response = requests.get(f"{self.base_url}/slots", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 200)

        data = response.json()
        print(f"Slots response: {data}")

        # Basic validation that we get a JSON response
        # The exact structure may vary, but we should at least get valid JSON
        self.assertIsInstance(data, (dict, list))

        # If it's a list, it should contain slot information
        if isinstance(data, list):
            # Check that each slot has expected fields if any slots exist
            for slot in data:
                self.assertIsInstance(slot, dict)
                # Slots typically have an id field
                if "id" in slot:
                    self.assertIsInstance(slot["id"], int)

        # If it's a dict, it might be an error or wrapper object, but is not acceptable
        elif isinstance(data, dict):
            # If there's an error, it should have an error field
            if "error" in data:
                self.assertIsInstance(data["error"], str)
                self.fail(
                    f"Error response from /api/v1/slots endpoint: {data['error']}"
                )
            else:
                # Fail
                self.fail("Unexpected response format for /api/v1/slots endpoint")

        # Now erase one of the slots
        if isinstance(data, list) and len(data) > 0:
            slot_id_to_erase = data[0].get("id")
            if slot_id_to_erase is not None:
                erase_response = requests.post(
                    f"{self.base_url}/slots/{slot_id_to_erase}?action=erase",
                    timeout=TIMEOUT_DEFAULT,
                )
                if erase_response.status_code == 200:
                    erase_data = erase_response.json()
                    print(f"Slots erase response: {erase_data}")
                    if "id_slot" in erase_data:
                        self.assertEqual(erase_data["id_slot"], slot_id_to_erase)
                    else:
                        self.fail(
                            f"Unexpected response from slots erase endpoint: {erase_data}"
                        )
                elif erase_response.status_code == 501:
                    error_data = erase_response.json()
                    print(f"Slots erase backend error response: {error_data}")
                    self.assertIn("error", error_data)
                    self.assertEqual(
                        error_data["error"].get("type"), "not_supported_error"
                    )
                    self.assertIn(
                        "--slot-save-path",
                        error_data["error"].get("message", ""),
                    )
                else:
                    error_data = erase_response.json()
                    print(f"Slots erase error response: {error_data}")
                    self.fail(
                        f"Failed to erase slot with id {slot_id_to_erase}, "
                        f"status code: {erase_response.status_code}"
                    )
            else:
                self.fail("No slot id found to erase in /api/v1/slots response")
        else:
            self.fail("No slots available to test erasure in /api/v1/slots endpoint")

    @skip_if_unsupported("slots")
    def test_023b_cache_tokens_telemetry(self):
        """A repeated conversation prefix surfaces cache_tokens in /stats."""
        client = self.get_openai_client()
        model = self.get_test_model("llm")

        shared_history = [
            {
                "role": "system",
                "content": "You are a concise assistant. " + "Context filler. " * 60,
            },
            {"role": "user", "content": "Reply with the single word: ready."},
        ]
        first = client.chat.completions.create(
            model=model,
            messages=shared_history,
            max_completion_tokens=10,
            stream=False,
        )
        followup = shared_history + [
            {"role": "assistant", "content": first.choices[0].message.content},
            {"role": "user", "content": "Reply with the single word: again."},
        ]
        client.chat.completions.create(
            model=model,
            messages=followup,
            max_completion_tokens=10,
            stream=False,
        )

        response = requests.get(f"{self.base_url}/stats", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertIn("cache_tokens", data)
        self.assertIn("cache_tokens_total", data)
        self.assertGreater(
            data["cache_tokens"],
            0,
            "second request repeats the first request's prefix, so llama-server "
            f"should reuse cached prompt tokens (stats: {data})",
        )
        self.assertGreater(data["cache_tokens_total"], 0)
        print(
            f"[OK] cache telemetry: cache_tokens={data['cache_tokens']}, "
            f"cache_tokens_total={data['cache_tokens_total']}"
        )

    @skip_if_unsupported("tokenize")
    def test_024_tokenize(self):
        """Test the /api/v1/tokenize endpoint for llamacpp backend."""
        # First ensure a model is loaded
        model = self.get_test_model("llm")

        # Load the model
        load_response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": model},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(load_response.status_code, 200)

        # Test the tokenize endpoint defaults (with_pieces = false)
        payload = {"content": "Hello world!"}
        response = requests.post(
            f"{self.base_url}/tokenize",
            json=payload,
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)

        data = response.json()
        print(f"Tokenize default response: {data}")

        # Test the tokenize endpoint with pieces
        payload = {"content": "Hello World!", "with_pieces": True}
        response = requests.post(
            f"{self.base_url}/tokenize",
            json=payload,
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)

        data_with_pieces = response.json()
        print(f"Tokenize response with pieces: {data_with_pieces}")

        # Basic validation that we get a JSON response with a tokens list for default response
        self.assertIsInstance(data, dict)
        self.assertIn("tokens", data)
        tokens = data["tokens"]
        self.assertIsInstance(tokens, list)
        self.assertGreater(len(tokens), 0, "Tokens list should not be empty")

        # Basic validation that we get a JSON response with a tokens list for with_pieces response
        self.assertIsInstance(data_with_pieces, dict)
        self.assertIn("tokens", data_with_pieces)
        tokens_with_pieces = data_with_pieces["tokens"]
        self.assertIsInstance(tokens_with_pieces, list)
        self.assertGreater(
            len(tokens_with_pieces), 0, "Tokens list should not be empty"
        )

        # Verify that the response conforms to the specified JSON output for default response
        for token in tokens:
            # Format 1: List of integers
            if isinstance(token, int):
                continue

        # Verify that the response conforms to the specified JSON output for with_pieces response
        for token in tokens_with_pieces:
            # Formats 2 & 3: List of objects with id and piece
            self.assertIsInstance(
                token, dict, f"Token should be an int or a dict, got {type(token)}"
            )
            self.assertIn("id", token)
            self.assertIn("piece", token)
            self.assertIsInstance(token["id"], int)

            # piece can be string (Format 2) or list of integers (Format 3)
            if isinstance(token["piece"], str):
                continue
            elif isinstance(token["piece"], list):
                for byte_val in token["piece"]:
                    self.assertIsInstance(byte_val, int)
            else:
                self.fail(f"Unexpected type for piece: {type(token['piece'])}")

        print("[OK] Tokenize response format verified")


if __name__ == "__main__":
    run_server_tests(LLMTests, "LLM/EMBEDDING/RERANKING/SLOTS TESTS", modality="llm")
