#!/usr/bin/env python3
"""Regression tests for auto_label.py (stdlib only, no network).

Run with: python .github/scripts/test_auto_label.py
"""

import importlib.util
import sys
from pathlib import Path

_SPEC = importlib.util.spec_from_file_location(
    "auto_label", Path(__file__).with_name("auto_label.py")
)
auto_label = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(auto_label)

REPO = "example/repo"


def _stub_gh(existing_labels):
    """Replace auto_label.run with a fake gh; returns the list of calls made."""
    calls = []

    def fake_run(cmd):
        calls.append(cmd)
        if cmd[:3] == ["gh", "label", "list"]:
            return "\n".join(existing_labels) + "\n"
        return ""

    auto_label.run = fake_run
    auto_label.repo_label_names.cache_clear()
    auto_label._CREATED_LABELS.clear()
    return calls


def test_every_known_label_is_described_in_the_prompt():
    """The schema lets the model pick any known label, so each needs its rule."""
    for label in auto_label.KNOWN_LABELS:
        if "::" in label:
            assert f"- {label} " in auto_label.SYSTEM_PROMPT, label
        else:
            assert label in auto_label.SYSTEM_PROMPT, label


def test_prompt_offers_no_label_the_parser_would_drop():
    offered = {
        line.split()[1]
        for line in auto_label.SYSTEM_PROMPT.splitlines()
        if line.startswith("- ") and "::" in line.split()[1]
    }
    assert offered <= auto_label.KNOWN_LABELS, offered - auto_label.KNOWN_LABELS


def test_label_definitions_are_valid():
    for label, (color, description) in auto_label.LABEL_DEFINITIONS.items():
        assert label in auto_label.KNOWN_LABELS, label
        assert len(color) == 6 and int(color, 16) >= 0, label
        assert 0 < len(description) <= 100, label


def test_parse_decision_keeps_one_label_per_family():
    out = auto_label.parse_decision(
        "engine::loom, engine::llamacpp, area::mcp, area::api, router, bug", []
    )
    assert out == ["engine::loom", "area::mcp", "router", "bug"]


def test_parse_decision_respects_existing_family_label():
    out = auto_label.parse_decision("engine::loom, area::models", ["engine::llamacpp"])
    assert out == ["area::models"]


def test_parse_decision_drops_unknown_labels():
    assert auto_label.parse_decision("engine::nope, area::jobs", []) == ["area::jobs"]


def test_only_labels_missing_from_the_repo_are_created():
    calls = _stub_gh(["engine::llamacpp", "area::api", "bug"])
    created = auto_label.create_missing_labels(
        ["engine::loom", "engine::llamacpp", "area::mcp", "bug"], REPO
    )
    assert created == ["engine::loom", "area::mcp"]
    creates = [c for c in calls if c[:3] == ["gh", "label", "create"]]
    assert [c[3] for c in creates] == ["engine::loom", "area::mcp"]
    assert all("--force" in c and REPO in c for c in creates)


def test_a_label_is_created_once_per_run():
    calls = _stub_gh([])
    auto_label.create_missing_labels(["engine::loom"], REPO)
    assert auto_label.create_missing_labels(["engine::loom"], REPO) == []
    assert len([c for c in calls if c[:3] == ["gh", "label", "create"]]) == 1
    assert len([c for c in calls if c[:3] == ["gh", "label", "list"]]) == 1


def test_labels_without_a_definition_are_never_created():
    _stub_gh([])
    assert auto_label.labels_to_create(["priority::made-up", "bug"], REPO) == []


def _run():
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_")]
    for test in tests:
        test()
        print(f"ok - {test.__name__}")
    print(f"\n{len(tests)} passed")


if __name__ == "__main__":
    _run()
    sys.exit(0)
