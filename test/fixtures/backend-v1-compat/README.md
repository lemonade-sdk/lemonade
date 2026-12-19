# V1 compatibility fixtures

`BackendDefinitionV1CompatTest` (`test/cpp/test_backend_definition_v1_compat.cpp`)
validates built-in schema-v1 definitions with `BackendDefinitionStore` and compares
the result with `compiled.json`. It covers `hrx`, `kokoro`, `moonshine`,
`onnxruntime`, `ryzenai`, `thinksound` and `trellis`, read from
`src/cpp/resources/backends/`.

`compiled.json` records, for each definition, its digest and SHA-256
fingerprints of the source bytes, the inserted records, the recursive expression
trees and every operation-program field, plus the ordered diagnostics for five
invalid variants: a wrong `schema_version`, an unknown key, a missing `launch`, a
duplicate `id`, and external origin. It also holds the complete installed feature
JSON. The test additionally checks the installed feature schema digest.

`hrx.v1.json` is the schema-v1 form of HRX. The embedded `hrx.json` is a v2 child
of `llamacpp`, so the test validates this file in its place. The test also checks
that the embedded `llamacpp.json`, without the LoRA records that
`test/cpp/llamacpp_lora_contract.h` removes, equals
`test/fixtures/backend-v2/llamacpp.candidate.json`.

`compiled.json` is a comparison oracle. After an intended change to one of these
definitions, the v1 validator or the installed features, regenerate it and review
the diff:

```sh
build/test_backend_definition_v1_compat --capture > test/fixtures/backend-v1-compat/compiled.json
```

`--capture` prints the current result instead of comparing it. CTest never passes
it.
