# Backend conformance

`tools/backend_conformance.py` runs a configured engine through an isolated, keyed `lemond` on a loopback port. Each run gets its own cache and configuration in a new `run-*` directory under `--work-dir` (default: `lemonade-conformance` in the system temporary directory). The tool registers existing local checkpoints by path, loads the requested backend, and shuts down the daemon when the checks finish. The run directory contains the daemon log, `lemond.log`.

The tool gets the resolved definition and selector from `GET /v1/backends/schema?definition=ID`. It checks the definition ID, digest, and execution identity reported by `GET /v1/health?backend_execution=true` before accepting a result. For a definition such as `halobox` that shares a recipe, it sends that definition's selector on every load.

| Check | Evidence |
| --- | --- |
| Lifecycle | The daemon lists the requested engine, unload removes it from health, and its Linux process or container exits. |
| Inference | A buffered chat operation returns a nonempty answer. Definitions without buffered chat can still run the other checks. |
| Reference | A greedy (`temperature: 0`) chat completion matches the expected SHA-256 digest byte for byte. Supply `--reference` with a JSON object or file containing `prompt`, `max_tokens`, and `sha256`. |
| Eviction | Two distinct models in the same one-slot residency pool displace one another and the first engine exits. Supply `--other`. |
| Device | The daemon reports the requested device option and the native Linux engine has attributable GPU activity or resident VRAM on the requested PCI device. The tool reads DRM client usage or the NVIDIA compute-process list. Supply `--device` and `--gpu-pci`. |
| Telemetry | Lemonade forwards at least one engine sample for the loaded model through `/metrics` (Prometheus) or `/v1/stats` (`engine_telemetry`). |
| Memory | Lemonade reports a valid parsed memory report under `/v1/stats` `engine_telemetry.<model>.memory` for definitions that declare `telemetry.memory_path`. |

A missing observation reports `not tested`. An unsupported capability reports `not applicable`. Results are independent. `--require CHECK` makes a check mandatory and may be repeated. The command exits 1 for a failed check or unmet requirement, and 2 if it cannot set up the run.

## Run it

Build `lemond` first. For a native engine, supply the same `*_bin` paths you would use in Lemonade's configuration. The tool reads only those settings from `--engine-config`. For a container, install the pinned image before running the command. Point `--definition` to an ID for a built-in definition or to a file for an external one. Use `--backends-d` to include any external parent definitions.

```bash
python3 tools/backend_conformance.py --lemond build/lemond \
    --definition llamacpp --backend cpu --engine-config ./engine-paths.json \
    --model /path/to/model.gguf --other /path/to/second-model.gguf \
    --require lifecycle --require inference --json
```

For example, `engine-paths.json` can contain `{"llamacpp":{"cpu_bin":"/path/to/llama-server"}}`. Use `--label` for a checkpoint whose type needs an explicit model label.

The device check reports the physical PCI addresses observed for the process. A pass on a single-GPU host confirms placement for that run. It does not infer PCI addresses from API device numbers. Container GPU placement, non-Linux process exit, and drivers without attributable data remain untested by this tool.

## Adapter bridge

`tools/adapt_engine.py --adapters /path/to/lemonade-engine-adapters` accepts the supported adapter revision named in the script. The bridge translates its legacy grading request into a new private conformance run using the generated definition and local checkpoints. The adapter gets the older level fields and the tail of the private daemon log after a failed L1, so its repair loop can read engine errors. In this mode the conformance tool exits 0 for L1 or higher, 1 for L0, and 2 for a setup error.

## Tests

`BackendConformanceUnitTest` covers the verdicts and process observations with fakes. `BackendConformanceHttpTest` runs the CLI against the built server and a local fake engine on Linux.

## Maintaining the built-in catalog

Build the `backend-definition-pins` target to print the resolved source, definition, dependency, and registry digests for the compiled policies. The tool checks the resolved declarations against the policy and reports violations. Review the output before updating the pins. Run the built `backend-definition-pins` with `--container-owners` to print the execution owner digest and semantics of each built-in container leaf.

The default `cpp-ci-tests` target exercises the current catalog and uses the committed oracle cases.
