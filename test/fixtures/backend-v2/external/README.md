# llama.cpp external contract CPU fixtures

`test/cpp/llamacpp_external_contract.h` mirrors the installed `llamacpp@1` export
contract from `src/cpp/server/backends/configured/backend_llamacpp_export.cpp`. Its
source, resolved definition and dependency pins select the embedded llama base.
The policy, owner-graph, per-slot mutation and registry pins in
`llamacpp.pins.json` are checked before test authority is constructed. The
registry digest also pins all installed ABI metadata. Changes to those pins
require review of the complete manifest and its admission failures.
`python3 test/backend_v2_external_contract_sync.py write` regenerates the header
and `llamacpp.pins.json` from the production contract; `check` verifies that they
match it.

`research-llama.json` is a local executable fork. An administrator supplies its
absolute executable path through `research-llama.cpu_bin` in the ordinary server
configuration. Its stable option IDs remain `backend`, `device`, `args` and
`parallel_requests`, with leaf-owned public names and no named CLI flags. The declaration removes the four
optional root hooks and selects the exact external-only install/launch profile.
`fork-b.json` extends it, owns a second set of names and removes both responses
owners. The grants are 17 at the base, 13 at research-llama, and 10 at fork-b.

`LlamaCppExternalForkTest` runs the noninstalled `test_llamacpp_external_fork`
executable, which launches the separate fake-engine executable through the
selected factory entry and `NativeProcess`. It checks argv, child environment,
request and response expectations, executable SHA-256 and PID, missing
executable/configuration, invalid arguments, readiness failure and teardown. Its
Python driver, `test/llamacpp_external_fork.py`, also checks that production
compile definitions and symbols contain no test injection.

`LlamaCppProductionForkTest` (`test/llamacpp_production_fork.py`) places both
forks in the `backends.d` of a production `lemond`, checks that
`POST /v1/backends/validate` rejects unauthorized variants, loads research-llama
over HTTP against the fake engine, and checks that the `lemond` and `lemonade`
binaries are unchanged.

Both tests use fake artifacts and loopback HTTP on the CPU. They do not cover real
models, native Windows or macOS builds, or accelerators.
