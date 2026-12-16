"""
SystemOne decision-model tests for Lemonade Server.

Tests POST /v1/systemone, the /v1/classify zero-shot path, and the router's
`systemone` and `zero_shot` classifier types against a llama.cpp decision model
(llama-server b11361 or later) or a FastFlowLM d3 model (FLM 1.0.11 or later).

Usage:
    python server_systemone.py --wrapped-server llamacpp --backend cpu
    python server_systemone.py --wrapped-server flm --backend npu

The negative tests run first and never pull the model.
"""

import requests

from utils.server_base import (
    ServerTestBase,
    ensure_optional_backend,
    get_config,
    run_server_tests,
    pull_model_with_retry,
)
from utils.capabilities import get_test_model, skip_if_unsupported
from utils.test_models import PORT, TIMEOUT_DEFAULT

TIMEOUT_DECISION = 600

STATE = (
    "Customer message: I was charged twice for my order last week "
    "and nobody has replied."
)
QUESTIONS = {
    "route": {
        "type": "choice",
        "instructions": "Which team should handle this?",
        "criteria": {"billing": None, "shipping": None, "technical": None},
    },
    "angry": {"type": "noul", "instructions": "Is the customer angry?"},
    "urgency": {
        "type": "score",
        "instructions": "How urgent is this?",
        "criteria": ["can wait", "this week", "today", "right now"],
    },
}
PARAGRAPH = (
    "The quarterly report shows revenue growth across all regions, driven by "
    "strong demand for cloud services and improved margins in hardware. "
)
# Long enough to overflow llama-server's default physical batch (512 tokens),
# short of the 4096 tokens lemond lets an encoder decision model read by default.
LONG_STATE = PARAGRAPH * 100
# About 37,000 tokens: over the 4096 tokens lemond lets an encoder decision
# model read by default, and over the 32,768-token window of the d3 models.
TOO_LONG_STATE = PARAGRAPH * 1600
# One question of each form that lemond renders differently for a `laya` model.
COUNT_QUESTIONS = {
    "choice": {
        "type": "choice",
        "instructions": "Which team should handle this?",
        "criteria": {
            "billing": "payments and refunds",
            "shipping": None,
            "technical": "app or website problems",
        },
    },
    "score": {
        "type": "score",
        "instructions": "How urgent is this?",
        "criteria": ["can wait", "this week", "today", "right now"],
    },
    "noul": {"type": "noul", "instructions": "Is the customer angry?"},
    "noul_described": {
        "type": "noul",
        "instructions": "Does it ask for money back?",
        "criteria": {"true": "the customer wants a refund"},
    },
}


def laya_rendering(question):
    """The question line and option texts that lemond's laya cut check counts,
    as laya_question_texts in llamacpp_systemone.cpp builds them."""
    kind = question["type"]
    criteria = question.get("criteria")
    options = []
    if kind == "choice":
        options = [f"{key}: {text}" if text else key for key, text in criteria.items()]
    elif kind == "score":
        options = [f"level {i}: {text}" for i, text in enumerate(criteria)]
    elif kind == "noul":
        defaults = {
            "true": "yes, the statement holds",
            "false": "no, the statement does not hold",
        }
        for key in ("true", "false"):
            options.append(f"{key}: {(criteria or {}).get(key) or defaults[key]}")
    return f"{kind} question: {question['instructions']}", options


class SystemOneTests(ServerTestBase):
    """Tests for /v1/systemone and its classification paths."""

    _model_pulled = False

    @classmethod
    def _ensure_model_pulled(cls):
        if cls._model_pulled:
            return
        model = get_test_model("systemone")
        print(f"\n[SETUP] Ensuring {model} is pulled...")
        pull_model_with_retry(model)
        print(f"[SETUP] {model} is ready")
        cls._model_pulled = True

    def _post(self, path, payload, timeout=TIMEOUT_DECISION):
        return requests.post(f"{self.base_url}/{path}", json=payload, timeout=timeout)

    def _payload(self, **overrides):
        payload = {
            "model": get_test_model("systemone"),
            "state": STATE,
            "questions": QUESTIONS,
        }
        payload.update(overrides)
        return payload

    def _assert_rejected(self, path, payload, context, expected_status=400):
        response = self._post(path, payload, timeout=TIMEOUT_DEFAULT)
        self.assertEqual(
            response.status_code,
            expected_status,
            f"{context}: expected {expected_status}, got {response.status_code}: "
            f"{response.text[:1000]}",
        )
        self.assertIn("error", response.json(), f"{context}: missing 'error' field")
        print(f"[OK] {context}: {response.status_code}")

    def test_001_missing_questions_error(self):
        """A request without questions is rejected before any model is loaded."""
        payload = self._payload()
        del payload["questions"]
        self._assert_rejected("systemone", payload, "Missing questions")

    def test_002_missing_state_error(self):
        """A request without a state is rejected before any model is loaded."""
        payload = self._payload()
        del payload["state"]
        self._assert_rejected("systemone", payload, "Missing state")

    def test_003_model_without_systemone_label_error(self):
        """A model that is not a decision model is refused without being loaded."""
        self._assert_rejected(
            "systemone",
            self._payload(model=get_test_model("llm")),
            "Model without the systemone label",
        )

    def test_004_classify_chat_model_error(self):
        """/v1/classify refuses a chat model before loading it into an LLM slot."""
        self._assert_rejected(
            "classify",
            {"model": get_test_model("llm"), "input": "hello", "labels": ["a", "b"]},
            "Classify on a chat model",
        )

    def test_005_systemone_label_on_onnx_error(self):
        """A `systemone` label on a backend that cannot answer is refused before a load."""
        if get_config()["offline"]:
            response = requests.get(
                f"{self.base_url}/system-info", timeout=TIMEOUT_DEFAULT
            )
            response.raise_for_status()
            state = response.json()["recipes"]["onnxruntime"]["backends"]["cpu"][
                "state"
            ]
            if state not in ("installed", "update_available", "update_required"):
                self.skipTest(
                    "ONNX Runtime must be installed before running this test offline"
                )

        ensure_optional_backend("onnxruntime", "cpu")
        name = "user.OnnxLabelledSystemOne"
        response = requests.post(
            f"{self.base_url}/models/register",
            json={
                "model_name": name,
                "recipe": "onnxruntime",
                "checkpoint": "example/not-a-decision-model-ONNX",
                "labels": ["classification", "systemone"],
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text[:1000])
        try:
            self._assert_rejected(
                "systemone",
                self._payload(model=name),
                "ONNX model labelled systemone",
            )
        finally:
            requests.post(
                f"{self.base_url}/delete",
                json={"model_name": name},
                timeout=TIMEOUT_DEFAULT,
            )

    def test_500_typed_answers(self):
        """One request answers a choice, a noul and a score question."""
        self._ensure_model_pulled()
        response = self._post("systemone", self._payload())
        self.assertEqual(response.status_code, 200, response.text[:1000])
        body = response.json()

        self.assertEqual(
            body.get("model"),
            get_test_model("systemone"),
            "Response must name the Lemonade model, not the GGUF path",
        )
        answers = body["answers"]

        route = answers["route"]
        self.assertEqual(
            set(route["probabilities"]), {"billing", "shipping", "technical"}
        )
        self.assertAlmostEqual(sum(route["probabilities"].values()), 1.0, places=3)
        self.assertIn(route["choice"], route["probabilities"])

        self.assertGreaterEqual(answers["angry"]["noul"], 0.0)
        self.assertLessEqual(answers["angry"]["noul"], 1.0)

        urgency = answers["urgency"]
        self.assertGreaterEqual(urgency["score"], 0.0)
        self.assertLessEqual(urgency["score"], 3.0)
        self.assertEqual(len(urgency["probabilities"]), 4)

        self.assertGreater(body["usage"]["input_tokens"], 0)
        print(f"[OK] typed answers: {answers}")

    def test_501_long_state(self):
        """A state far beyond the default physical batch is answered."""
        self._ensure_model_pulled()
        response = self._post(
            "systemone",
            self._payload(
                state=LONG_STATE,
                questions={
                    "topic": {
                        "type": "choice",
                        "instructions": "What is the topic?",
                        "criteria": {"finance": None, "sports": None},
                    }
                },
            ),
        )
        self.assertEqual(response.status_code, 200, response.text[:1000])
        tokens = response.json()["usage"]["input_tokens"]
        self.assertGreater(tokens, 2048)
        print(f"[OK] long state: {tokens} tokens")

    def test_502_classify_with_labels(self):
        """/v1/classify scores exactly the labels it is sent."""
        self._ensure_model_pulled()
        labels = ["coding", "pii", "cooking", "eating"]
        response = self._post(
            "classify",
            {
                "model": get_test_model("systemone"),
                "input": "I want to learn about baking so that I can make a cheesecake",
                "labels": labels,
            },
        )
        self.assertEqual(response.status_code, 200, response.text[:1000])
        scores = response.json()["labels"]
        self.assertEqual(set(scores), set(labels))
        self.assertAlmostEqual(sum(scores.values()), 1.0, places=3)
        self.assertEqual(max(scores, key=scores.get), "cooking")
        self.assertIs(response.json().get("truncated"), False)
        print(f"[OK] classify with labels: {scores}")

    def test_503_classify_without_labels_error(self):
        """A decision model has no label set of its own, so labels are required."""
        self._ensure_model_pulled()
        self._assert_rejected(
            "classify",
            {"model": get_test_model("systemone"), "input": "hello"},
            "Classify without labels",
        )

    def test_504_router_policy(self):
        """A router policy uses both the systemone and the zero_shot types."""
        decider = get_test_model("systemone_router")
        pull_model_with_retry(decider)
        default_model = get_test_model("llm")
        capable_model = get_test_model("llm_capable")
        collection = "user.Test-Router-SystemOne"
        policy = {
            "version": "1",
            "model_name": collection,
            "recipe": "collection.router",
            "components": [default_model, capable_model, decider],
            "routing": {
                "candidates": [default_model, capable_model],
                "default_model": default_model,
                "classifiers": [
                    {
                        "id": "pii",
                        "type": "systemone",
                        "model": decider,
                        "default_label": "true",
                        "question": {
                            "type": "noul",
                            "instructions": "Does the message contain personal data?",
                        },
                    },
                    {
                        "id": "topic",
                        "type": "zero_shot",
                        "model": decider,
                        "labels": ["chit-chat", "coding"],
                    },
                ],
                "rules": [
                    {
                        "id": "pii-local",
                        "match": {"classifier": "pii", "min_score": 0.5},
                        "route_to": default_model,
                    },
                    {
                        "id": "code-to-capable",
                        "match": {
                            "classifier": "topic",
                            "label": "coding",
                            "min_score": 0.5,
                        },
                        "route_to": capable_model,
                    },
                ],
            },
        }
        # See _pull_model_streaming in utils/server_base.py for do_not_upgrade.
        response = requests.post(
            f"http://localhost:{PORT}/api/v1/pull",
            json={**policy, "do_not_upgrade": True},
            timeout=1800,
        )
        self.assertEqual(response.status_code, 200, f"register failed: {response.text}")
        try:
            for prompt, rule in [
                ("Hi, my SSN is 123-45-6789, please update my file.", "pii-local"),
                (
                    "Write a Python function that merges two sorted linked lists.",
                    "code-to-capable",
                ),
            ]:
                response = self._post(
                    "routing/validate",
                    {"policy": policy, "prompt": prompt, "route_trace": True},
                )
                self.assertEqual(response.status_code, 200, response.text[:1000])
                decision = response.json()["decision"]
                self.assertEqual(decision.get("matched_rule"), rule, decision)
                for entry in decision["trace"]:
                    self.assertIsNotNone(
                        entry.get("score"),
                        f"classifier failed instead of scoring: {entry}",
                    )
                print(f"[OK] router: {prompt[:30]!r} -> {rule}")
        finally:
            requests.post(
                f"{self.base_url}/delete",
                json={"model_name": collection},
                timeout=TIMEOUT_DEFAULT,
            )

    def test_505_state_longer_than_window(self):
        """A state beyond the context window is a client error, not a 500."""
        self._ensure_model_pulled()
        response = self._post("systemone", self._payload(state=TOO_LONG_STATE))
        self.assertEqual(response.status_code, 400, response.text[:1000])
        self.assertEqual(
            response.json()["error"].get("code"), "context_length_exceeded"
        )
        print(f"[OK] too-long state: {response.json()['error']['message']}")

    def test_514_classify_text_longer_than_window(self):
        """/v1/classify refuses a text beyond the context window with a 400."""
        self._ensure_model_pulled()
        response = self._post(
            "classify",
            {
                "model": get_test_model("systemone"),
                "input": TOO_LONG_STATE,
                "labels": ["finance", "cooking"],
            },
        )
        self.assertEqual(response.status_code, 400, response.text[:1000])
        self.assertEqual(
            response.json()["error"].get("code"), "context_length_exceeded"
        )
        print(f"[OK] too-long classify text: {response.json()['error']['message']}")

    def test_515_ctx_size_is_not_forwarded(self):
        """`ctx_size` only sizes the load; the backend never sees it."""
        self._ensure_model_pulled()
        response = self._post("systemone", self._payload(ctx_size=8192))
        self.assertEqual(response.status_code, 200, response.text[:1000])
        self.assertEqual(set(response.json()["answers"]), set(QUESTIONS))
        print("[OK] ctx_size accepted")

    @skip_if_unsupported("laya_decision_type")
    def test_508_null_state_reaches_model(self):
        """`state: null` passes lemond; a laya model then refuses it itself."""
        self._ensure_model_pulled()
        response = self._post("systemone", self._payload(state=None))
        self.assertEqual(response.status_code, 400, response.text[:1000])
        message = response.json()["error"]["message"]
        self.assertNotIn("Missing required argument", message)
        self.assertIn('"state" must be provided', message)
        print(f"[OK] null state reached the model: {message}")

    @skip_if_unsupported("laya_decision_type")
    def test_509_classify_label_cut_error(self):
        """/v1/classify refuses a label that a laya model would cut."""
        self._ensure_model_pulled()
        long_label = "a request about " + " ".join(["refund"] * 80)
        self._assert_rejected(
            "classify",
            {
                "model": get_test_model("systemone"),
                "input": "I was charged twice.",
                "labels": [long_label, "other"],
            },
            "Classify with a label longer than the model reads",
        )

    def test_510_answers_report_truncated(self):
        """lemond adds truncated to each answer; the decision model never cuts the state."""
        self._ensure_model_pulled()
        response = self._post("systemone", self._payload())
        self.assertEqual(response.status_code, 200, response.text[:1000])
        for question_id, answer in response.json()["answers"].items():
            self.assertIs(answer.get("truncated"), False, question_id)
        print("[OK] every answer has truncated: false")

    @skip_if_unsupported("laya_decision_type")
    def test_511_systemone_question_cut_error(self):
        """/v1/systemone refuses a question that a laya model would cut."""
        self._ensure_model_pulled()
        long_instructions = "Decide whether " + " ".join(["this"] * 400) + " is urgent."
        self._assert_rejected(
            "systemone",
            self._payload(
                questions={"q": {"type": "noul", "instructions": long_instructions}}
            ),
            "SystemOne question longer than the model reads",
        )

    def test_512_object_form_choice_policy_error(self):
        """A policy choice must be an array, so the options keep their order."""
        decider = get_test_model("systemone_router")
        policy = {
            "version": "1",
            "model_name": "user.Test-Router-Object-Choice",
            "recipe": "collection.router",
            "components": [get_test_model("llm"), decider],
            "routing": {
                "candidates": [get_test_model("llm")],
                "default_model": get_test_model("llm"),
                "classifiers": [
                    {
                        "id": "team",
                        "type": "systemone",
                        "model": decider,
                        "default_label": "billing",
                        "question": {
                            "type": "choice",
                            "instructions": "Which team?",
                            "criteria": {"shipping": None, "billing": None},
                        },
                    }
                ],
                "rules": [],
            },
        }
        response = requests.post(
            f"http://localhost:{PORT}/api/v1/pull", json=policy, timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response.status_code, 400, response.text[:1000])
        self.assertIn("must be an array", response.text)
        print("[OK] object-form choice refused at registration")

    def _count_tokens(self, text):
        response = requests.post(
            f"{self.base_url}/tokenize", json={"content": text}, timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response.status_code, 200, response.text[:1000])
        return len(response.json()["tokens"])

    @skip_if_unsupported("laya_decision_type")
    def test_513_laya_rendering_matches_prompt_length(self):
        """lemond counts the prompt that llama-server builds for a laya model.

        usage.input_tokens is the prompt llama-server ran, so a template change
        upstream makes it differ from lemond's count. Julia-1's template drops
        the key, the "level i:" prefix and the default yes/no text, so lemond's
        count is only an upper bound there, which still keeps its cut check safe.
        """
        for model, exact in (
            (get_test_model("systemone_router"), True),
            (get_test_model("systemone"), False),
        ):
            pull_model_with_retry(model)
            for question_id, question in COUNT_QUESTIONS.items():
                response = self._post(
                    "systemone",
                    {
                        "model": model,
                        "state": STATE,
                        "questions": {question_id: question},
                    },
                )
                self.assertEqual(response.status_code, 200, response.text[:1000])
                actual = response.json()["usage"]["input_tokens"]
                # /tokenize answers with the tokenizer of the model just used.
                line, options = laya_rendering(question)
                predicted = (
                    4  # [CLS] and three [SEP]
                    + self._count_tokens(line)
                    + sum(1 + self._count_tokens(" " + option) for option in options)
                    + self._count_tokens(STATE)
                )
                context = (
                    f"{model} {question_id}: lemond {predicted}, llama-server {actual}"
                )
                if exact:
                    self.assertEqual(predicted, actual, context)
                else:
                    self.assertGreaterEqual(predicted, actual, context)
                print(f"[OK] {context}")

    def test_506_option_order_reaches_model(self):
        """The options reach the model in the client's order, which it scores by."""
        self._ensure_model_pulled()
        route = QUESTIONS["route"]
        reversed_route = {
            **route,
            "criteria": dict(reversed(list(route["criteria"].items()))),
        }
        scores = []
        for question in (route, reversed_route):
            response = self._post(
                "systemone", self._payload(questions={"route": question})
            )
            self.assertEqual(response.status_code, 200, response.text[:1000])
            probabilities = response.json()["answers"]["route"]["probabilities"]
            self.assertEqual(
                list(probabilities),
                list(question["criteria"]),
                "The answer must list the options in the order they were asked",
            )
            scores.append(probabilities)
        # Re-sorted options would make the two requests identical. The decision
        # model is deterministic and scores options by position; an
        # order-invariant model gives equal scores and fails this check.
        self.assertNotEqual(scores[0], scores[1])
        print(f"[OK] option order: {scores[0]} vs {scores[1]}")

    def test_507_router_choice_keeps_option_order(self):
        """A router choice question given as an array reaches the model in that order."""
        decider = get_test_model("systemone_router")
        pull_model_with_retry(decider)
        default_model = get_test_model("llm")
        options = ["technical", "shipping", "billing"]
        question = {
            "type": "choice",
            "instructions": "Which team should handle this?",
            "criteria": options,
        }
        collection = "user.Test-Router-SystemOne-Order"
        policy = {
            "version": "1",
            "model_name": collection,
            "recipe": "collection.router",
            "components": [default_model, decider],
            "routing": {
                "candidates": [default_model],
                "default_model": default_model,
                "classifiers": [
                    {
                        "id": "team",
                        "type": "systemone",
                        "model": decider,
                        "question": question,
                    }
                ],
                # min_score 0 makes every option's condition evaluate and trace.
                "rules": [
                    {
                        "id": "probe",
                        "match": {
                            "all": [
                                {"classifier": "team", "label": o, "min_score": 0.0}
                                for o in options
                            ]
                        },
                        "route_to": default_model,
                    }
                ],
            },
        }
        # See _pull_model_streaming in utils/server_base.py for do_not_upgrade.
        response = requests.post(
            f"http://localhost:{PORT}/api/v1/pull",
            json={**policy, "do_not_upgrade": True},
            timeout=1800,
        )
        self.assertEqual(response.status_code, 200, f"register failed: {response.text}")
        try:
            direct = self._post(
                "systemone",
                {
                    "model": decider,
                    "state": STATE,
                    "questions": {
                        "q": {**question, "criteria": {o: None for o in options}}
                    },
                },
            )
            self.assertEqual(direct.status_code, 200, direct.text[:1000])
            expected = direct.json()["answers"]["q"]["probabilities"]

            response = self._post(
                "routing/validate",
                {"policy": policy, "prompt": STATE, "route_trace": True},
            )
            self.assertEqual(response.status_code, 200, response.text[:1000])
            traced = {
                entry["label"]: entry["score"]
                for entry in response.json()["decision"]["trace"]
            }
            for option in options:
                self.assertAlmostEqual(traced[option], expected[option], places=6)
            print(f"[OK] router option order: {traced}")
        finally:
            requests.post(
                f"{self.base_url}/delete",
                json={"model_name": collection},
                timeout=TIMEOUT_DEFAULT,
            )


if __name__ == "__main__":
    run_server_tests(
        SystemOneTests,
        "SYSTEMONE TESTS",
        modality="systemone",
        default_wrapped_server="llamacpp",
    )
