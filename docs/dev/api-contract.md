# Downstream API Contract

Apps such as Unsloth Studio and AnythingLLM embed or drive `lemond` and pin the API surface they call. The contract in `test/contract/` records that surface and fails CI when a change breaks it. The design comes from [RFC #3732](https://github.com/lemonade-sdk/lemonade/discussions/3732).

## Files

| File | What it holds |
|---|---|
| `test/contract/contract.json` | The rows `C-01`...`C-28`: routes, locked fields with types, and behavior rules. IDs are stable for the life of a major. |
| `test/contract/contract-lock.json` | Every locked field of the current major. While `released` is true, a field may not be removed or retyped, a row may not be dropped, and a gated row may not be downgraded. |
| `test/contract/consumers/*.json` | Each downstream app and the row IDs it depends on, traced to its source. |
| `test/contract/test_contract_static.py` | Offline checks: spec, lock, consumer references, and agreement with the route sources, `server_models.json`, `backend_versions.json` and `defaults.json`. |
| `test/contract/server_contract.py` | One live test per row against a running server, plus a launched `lemond` for authentication (C-09) and the launch interface (C-15). |
| `test/contract/consumer_flows.py` | Each app's real call sequence, including its fallbacks and failure rules. |

Field paths use `a.b`, `a[].b` (each array element), `a{}.b` (each map value) and `key?` (may be absent). Types are `string`, `integer`, `number`, `boolean`, `array`, `object`, `null`, joined with `|`.

## Gated and tested rows

- **Gated**: a regression blocks the release. A deliberate change needs compatibility-owner approval, a new major and a release note.
- **Tested**: a regression fails the PR but does not block the release.

Additions are free: a new optional field, a new label or a new route needs no approval beyond normal review. Rows `C-13` and `C-14` (release URL and archive layout) are registered but still `pending`.

## Running

```bash
python test/contract/test_contract_static.py                      # no server needed
python test/contract/server_contract.py --lemond-binary <lemond>  # server on 13305
python test/contract/consumer_flows.py --lemond-binary <lemond>
LEMONADE_CONTRACT_HEAVY=1 python test/contract/server_contract.py # adds C-20..C-22
```

In CI, `api_contract.yml` runs the static checks on every PR. The `API contract (live)` job in `cpp_server_build_test_release.yml` runs the live suites; the release job depends on it. The heavy tier runs on release refs and on PRs labeled `api-contract`.

## Changing the contract

`test/contract/` has a narrow CODEOWNERS entry, so a PR that edits the server and the contract together still needs compatibility-owner review. `api_contract_notify.yml` comments on such PRs with the changed rows and the consumers that depend on them, and adds the `api-contract` label.

1. Edit `contract.json` (and the tests, if behavior changed).
2. Run `python test/contract/test_contract_static.py --update` and commit the refreshed lock in the same PR.
3. For a breaking change to a released major, bump `major`, add a release note, and tell the affected consumers.

Major 1 is locked (`"released": true` in `contract-lock.json`) because the surface it records already ships to these apps. A new major starts unreleased; set `released` to true when the first release that ships it is cut.

## Adding a consumer

Add `test/contract/consumers/<app>.json` with the app's source location and the row IDs it calls, add any rows its call sites need, and add its call sequence to `consumer_flows.py`.
