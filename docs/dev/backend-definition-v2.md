# Backend definition v2 composition contract

V2 resolves and executes definitions from an immutable startup snapshot. The
production catalog, the `backends/validate` route (which the CLI calls) and the
configured server admit hook-free external v2 definitions and confined children
of the `llamacpp@1` export. Structural checking or resolution alone cannot
authorize hooks or establish execution. Representation 1 is the default public
schema projection.

The built-in v2 definitions in `src/cpp/resources/backends/` are `llamacpp`,
`hrx` (recipe `llamacpp-hrx`), `gufo`, `rocmfpx` and `halogen`, plus three
container definitions that attach to an existing recipe: `halobox` and `nathanw`
register as backend selectors under the `llamacpp` recipe, and `ds4_rocm`
supplies the `ds4` recipe's descriptor and registration. Every other built-in
definition there is schema v1. See
[Runtime local backends](runtime-backends.md#builtin-v2-inheritance) for HRX
inheritance and [Container declarations in v2](container-definitions-v2.md) for
the container leaves.

## Schema and declaration boundary

`schemas/backend-definition-v2.schema.json` is self-contained. Its main root
validates the composition envelope; `#/$defs/Declaration` validates the complete
materialized declaration. All references are local. V2 carries its own copies of
the v1 payload definitions; the v1 schema is not shared or extended. In particular,
extending a closed v1 record with `allOf` would still reject added properties.

The v2 checker implements every validation keyword used by its schema: local
`$ref`, `anyOf`, `oneOf`, `type`, `const`, `enum`, `minLength`, `maxLength`, `pattern`,
`minimum`, `maximum`, `items`, `minItems`, `maxItems`, `uniqueItems`, `properties`,
`required`, and `additionalProperties`. `$schema`, `$id`, and `$defs` provide schema metadata
and reference storage. Keyword auditing rejects unsupported validation keywords;
the checker is not a general Draft 2020-12 implementation. String length is counted
in Unicode code points; composition pointers also have a stricter UTF-8 byte bound.

`ResolvedDefinition` and `BackendDefinition` are distinct types. The former has no
executable programs, function pointers, grants, compatibility attachments, or
inserted defaults. It cannot be silently passed to `ConfiguredBackendEntry::make`.
Resolution never strips record IDs to send the result through the v1 compiler.
Compilation uses a separate copy of the declaration (see
[Immutable execution compilation](#immutable-execution-compilation)).

## Envelope

The closed envelope contains required integer `schema_version: 2`, `id`, and
`recipe`, and optional `extends`, `merge`, and `edits`. Identifiers match
`^[a-z][a-z0-9._-]*$`. Both identity fields belong to the leaf and are never
inherited. `merge` defaults to `{}` and `edits` defaults to `[]`.

`extends` has exactly one of these closed forms:

```json
{"builtin":"llamacpp","contract":1,"expected_digest":"sha256:..."}
```

```json
{"external":"local-base","expected_digest":"sha256:..."}
```

`expected_digest` is optional and, when present, is `sha256:` followed by 64
lowercase hexadecimal digits. It compares the parent's materialized declaration
hash. Built-in contracts are integers from 1 through 4,294,967,295. External
references have no contract member. No filename, URL, search path, environment
substitution, or multiple-parent form is supported.

Source namespace and contract are loader-owned facts. Built-in source-table keys
require a positive contract; external keys require contract zero. Envelope `id`
must equal its source-table key. JSON cannot claim loader authority. Only v2
sources can participate in the v2 graph. The data-only resolver owns snapshots, dependency lookup, cycle checking, and
source admission.

`merge` is a partial object restricted to these payload members: `kind`,
`metadata`, `install`, `artifacts`, `containers`, `launch`, `operations`, `hooks`,
`model_contract`, `unsupported_messages`, and `rationale`. Nested fragments may be
incomplete; complete validation occurs after composition. Neither `merge` nor edits may
change `schema_version`, `id`, `recipe`, or composition-control fields.

## Merge algebra

Resolution first obtains the parent's declared payload, applies `merge`, then
executes edits in source order. It reconstructs the complete object using the
leaf's identity and version. Defaults are not part of this process.

| Input | Result |
| --- | --- |
| Omitted member | Inherit the existing value |
| Object over object | Recursively merge members |
| Array over any value | Replace the whole array, preserving supplied order |
| Scalar over any value | Replace, preserving JSON type |
| Object over a non-object | Replace with the supplied object |
| `null` | Store literal null |
| `{}` over an object | Keep inherited members |
| `[]` | Replace with the empty array |

Objects inside `literal`, option `default_value`, and metadata `config_extra`
remain data. Operator-looking values do not perform edits. Null never means delete.

## Stable record identities

| Array pointer | Identity field |
| --- | --- |
| `/metadata/options` | `id` |
| `/metadata/support` | `id` |
| `/install/cases` | `id` |
| `/install/native/cases` | `id` |
| `/launch/execution/cases` | `id` |
| `/launch/mounts` | `id` |
| `/launch/checks` | `id` |
| `/launch/argv` | `id` |
| `/launch/custom_args/defaults` | `id` |
| `/launch/diagnostics` | `id` |
| `/operations` | `id` |
| `/launch/ports` | `name` |
| `/launch/environment/set` | `name` |

Each record structurally requires the correct field and type. Identity uniqueness
is a resolver relationship check, not `uniqueItems`: records with different data
can still have the same ID. A public option `name` is independent of its stable
`id`. Backend/custom-argument selectors and `{ "option": "device" }` expressions
refer to stable option IDs. The latter has optional `type` and `default` members.
Other arrays, including hook lists, expression operands, aliases, model modes,
and preparation order, support whole-array replacement only.

## Ordered edits and preconditions

Every edit is a closed object. `op` and a nonempty `path` are required. Pointers
use RFC 6901 escaping (`~0` and `~1`); empty object keys and numeric object keys
are legal. Numeric array traversal and `-` append syntax are forbidden. Intermediate
objects are never implicitly created. `path` starts at the payload root.

`match`, when supplied, is exactly `{ "id": Identifier }` or
`{ "name": NonemptyString }`. It selects exactly one record in a registered
array and must use that array's identity field. Optional `at` is a nonempty pointer
relative to that record and requires `match`. Traversing from a selected record
into an array by numeric index is still forbidden.

| Operator | Value | Required target state | Effect |
| --- | --- | --- | --- |
| `merge` | Required object | Existing object | Recursive merge |
| `replace` | Required arbitrary JSON | Existing member/record | Whole-value replacement |
| `clear` | Forbidden | Existing object/array | Empty, retaining container type |
| `remove` | Forbidden | Existing member/record | Delete |
| `add` | Required arbitrary JSON | Absent member with existing object parent, or registered array | Create member or insert complete record |

Adding a record requires a fresh identity. Array insertion appends unless `before`
or `after` selects an existing record. Anchors must match exactly once and use
the correct identity field. They are mutually exclusive and only legal on an
unmatched `add`. A matched `add` requires nonempty `at` and adds an absent member
inside that record.

A selected record's identity cannot be changed, removed, or cleared, including
through whole-record replacement. Rename records with remove/add. Whole-array
replacement is allowed and authors all supplied records anew.

Edits execute sequentially with explicit preconditions. Removing a member then
replacing it fails with `missing_target`; the error relates the removal event.
Repeated replacements succeed and the last value wins. Replacing a container then
adding a member inside it is valid. There is no blanket overlap prohibition.
Failure publishes no result and cannot mutate a cached parent or an earlier result.

## Complete declaration additions

The closed declaration requires `schema_version:2`, `id`, `recipe`, `kind`,
`metadata`, `install`, `launch`, and at least one operation. `kind` is `local` or
`container` (see [Container data](#container-data)). Metadata requires
`display_name`, `server_name`, and `binary`. Remote execution is not accepted.
Other payload constraints retain the v1 vocabulary with the following adaptations:

- Required stable IDs on the arrays listed above.
- Option expressions using stable option IDs.
- Raw argv `{id,args,when?}` or flag argv
  `{id,flag,value?,when?,aliases?,reserve?,emit?}`. The forms are mutually
  exclusive. Reservation is `always`, `when_active`, or `never`; compilation
  defaults it to `always`. Omitted conditions default to active. `emit` places an
  active flag record `before_custom_args` (default), `after_custom_args`, or
  `never` (the record only reserves its spellings), or emits it
  `unless_custom_args` already name the flag or one of its aliases.
- Optional artifact `required_when` expressions.
- Custom-argument defaults require `id`, `stage` (`runtime_options` or `launch`),
  and `respect_merge_args`, with optional `when`.
- Environment preset `hook`; an OS-specific cwd map requiring Windows, Linux,
  and macOS entries; and `context_floor`, a closed map of canonical model types
  (`llm`, `embedding`, `reranking`, `transcription`, `image`, `tts`,
  `audio-generation`, `classification`, `mesh`) to nonnegative integers.
- Root hook slots `backend`, `install_context`, `runtime_options`, `environment`,
  and `system`, alongside the v1 slots. Structural hook acceptance does
  not assert installed hook availability or authorization.
- Optional `model_contract`: `halogen_hgn_v1`, `ds4_rocm_v1` or
  `llamacpp_decision_v1`.
- Optional support-row `excluded_families`: device families (same shape as
  `devices`) that make the row unsupported on a host that has one, such as
  `gfx950` for llama.cpp's Vulkan row.
- Rationale targets have `subject`, optional `match`, and optional `at` requiring
  `match`. Empty `subject` selects the whole declaration. Numeric traversal into
  arrays is rejected; whole-array subjects remain legal. Record-aware targets
  preserve the intended referent across insertion or reordering.

Pure relationship validation covers keyed identities, option-ID references,
public-name/config-key uniqueness, rationale referents, and composition phase
relationships. Installed hook lookup happens during authorization and
compilation; executable adapter binding happens during binding.

## Provenance and diagnostics

The resolver API retains source locations, record-aware targets, deletion
locations, and an authorship journal. An equal-value replacement is newly authored,
even though it preserves effective bytes. Hook authorization depends on this
distinction. Removed and re-added records have new authorship. Provenance
tracks logical records rather than numeric array positions.

Diagnostics contain `code`, symbolic `definition`, source `pointer`, `message`,
optional `effective_pointer` and `origin`, and related source locations. An invalid
child edit points inside `/edits/N/value`; inherited failures point to the parent;
removed required members point to the removal. Missing dependencies and cycles
point to `/extends`. Messages never include local labels, server paths, or raw
secret values. Diagnostics sort by symbolic definition, source pointer, and code;
retain at most 100 entries with a separate `truncated` flag. Related locations are
also charged before retention. Budget failure never returns a definition.

## Bounds

| Resource | Limit | Admission point |
| --- | --- | --- |
| One source | 1 MiB | Before copying caller bytes |
| Chain, including leaf | 8 documents | Before parent descent; cycles checked first |
| Unique closure source bytes | 8 MiB | Before retaining/parsing a new closure source |
| Source nesting | 64 | Before parser container push/DOM construction |
| Closure source nodes | 262,144 | Before node construction |
| Edits per document | 1,024 | Before edit-array retention |
| Pointer UTF-8 bytes | 4,096 | Before decoding, tokenization, or joining |
| Effective nesting | 64 | Before subtree insertion/copy |
| Effective compact bytes/nodes | 1 MiB / 65,536 | Before parent clone and each mutation |
| Cumulative payload work/visits | 16 MiB / 1,048,576 | Before each traversal/copy/serialization contribution |
| Snapshot documents/source bytes | 1,024 / 64 MiB | Before ownership/index growth |
| Retained resolved/provenance logical data | 128 MiB | Before cache, origin, journal, and dependency insertion |

Use `increment > limit - used` checked arithmetic. Bounded source preflight must
precede DOM construction and reject duplicate keys. SAX callbacks alone do not
bound the nlohmann lexer string scratch allocated before callbacks; source admission
and preflight must bound scratch too. Cache subtree nodes/depth/exact compact bytes,
including escaped keys and delimiters. Memoized parents still incur each child's
logical output and work charges. Removal does not refund cumulative work. The
128 MiB limit concerns logical data, not process RSS. The bounds tests instrument
DOM, clone, origin, and pointer admission seams.

## Identity serialization

Canonical means the tested nlohmann JSON compact serialization policy: sorted
object keys, preserved array order, explicit field presence, and its numeric
serialization. This is not a claim of JCS compliance. Reject nonfinite numbers and
integer tokens that overflow into floating representation. Test `1` versus `1.0`,
signed/unsigned boundaries, exponent spellings, Unicode, and negative zero.

```text
source_digest = SHA256("lemonade.backend-source.v2\n" + canonical(envelope))
definition_hash = SHA256("lemonade.backend-definition.v2\n" + canonical(declaration))
dependency_digest = SHA256("lemonade.backend-dependencies.v2\n" + canonical({
  "resolver_revision": 1,
  "leaf_source_digest": source_digest,
  "parents": [root-to-immediate-parent identities]
}))
```

Parent identities contain loader-owned document keys, source digests, and
materialized definition hashes. Formatting changes preserve all canonical hashes.
Overridden parent changes may preserve the effective hash while changing dependency
identity. Different edit histories with equal output retain equal definition hashes
and distinct source identities. V1 definitions keep their own serialization and hash.

The resolver also computes policy digests over presentation-free projections:

```text
policy_source_digest = SHA256("lemonade.backend-policy-source.v2\n" + canonical(policy_envelope(envelope)))
policy_definition_hash = SHA256("lemonade.backend-policy-definition.v2\n" + canonical(policy_declaration(declaration)))
policy_dependency_digest = SHA256("lemonade.backend-policy-dependencies.v2\n" + canonical({
  "resolver_revision": 1,
  "leaf_source_digest": policy_source_digest,
  "parents": [root-to-immediate-parent policy identities]
}))
```

`policy_declaration` removes the root `rationale`; metadata `display_name`,
`web_display_name` and `about`; option `help`, `group` and `ui`; and support
`device_summary`. `policy_envelope` strips the same fields from `merge` and drops
edits that only target them. Parent policy identities contain the document key,
policy source digest and policy definition hash. Export contracts and builtin
execution policies pin the policy digests, so presentation edits do not
invalidate those pins. Authorization grants, catalog admission identities, the
compilation identity and reported `definition_hash` values use the full digests.

## Worked examples

`test/fixtures/backend-v2/llamacpp.example.json` and `hrx.example.json` are
composition examples. The llama.cpp example contains eleven protocol records and
one sample support row and release case. The HRX example removes the context floor
and vanilla-only hook references; its replace-environment/add-variable sequence is
intentionally valid ordered editing. Neither file is a production definition or an
authorized external hook consumer; the production declarations are
`src/cpp/resources/backends/llamacpp.json` and `hrx.json`.

`algebra.json` retains both positive worked cases and the numeric-index,
replace-after-remove, and missing-anchor rejections with exact diagnostics.
`contract.json` contains independent structural acceptance/rejection cases.

## Data resolver implementation

`make_v2_source_snapshot` preflights admitted byte views with SAX, rejects decoded
key duplicates, and validates the envelope grammar using control-only scratch
records. It owns source bytes and loader keys, without retaining local labels.
The lexer scratch and duplicate-key sets are bounded by raw source admission;
no unbounded token can precede that check. Dependency closure limits are checked
before constructing payload DOMs. A resolver with lower limits rechecks source
admission before using its snapshot.

`DefinitionResolver::resolve` uses a single-parent dependency walk and a private
transaction cache. Its immutable nodes cache exact compact bytes, nodes, and depth.
Object merge and edits project the complete new root before constructing changed
nodes. Unaffected nodes and their compact origin chains remain shared. Published
results contain an independent JSON declaration and immutable provenance; failed
children cannot modify parents. Retention accounting conservatively charges
admitted scratch, copies, indexes, dependency data, journal records, and cached
results as logical data. It does not estimate allocator overhead or promise an RSS
ceiling. Cache hits still charge the transaction's logical output budget.

`origin_at` accepts effective JSON pointers, including numeric positions for
inspection. Editing and rationale resolution forbid numeric array traversal.
Origins follow nodes across array insertion/removal, while tombstones cover
explicit removals, clear/replace operations, and container replacement during
merge. Re-authored data takes precedence over an older removal when reporting a
missing descendant. The authorship journal includes equal-value replacements.
Diagnostics and related locations share the diagnostic record budget.

The structural checker implements the six shipped string patterns: four with
linear hand-written matchers, and the command-basename and container-repository
patterns with `std::regex` on strings of at most 256 characters. The schema audit
rejects unknown patterns as well as unsupported keywords. Relationship checking
follows schema expression locations and leaves arbitrary JSON values opaque. It
checks stable/public/config-key identities, option references, rationale targets,
preparation dependencies, environment-hook presence, release-case presence, and
declared readiness/watchdog ports. Hook lookup, authorization, expression
compilation, and adapter checks belong to the later authorization, compilation
and binding stages.

`descriptor_from_declaration(declaration, origin, platform)` is a pure data mapper.
It rejects unknown enums and OS names. Generated descriptors for builtin v2 leaves
apply it to the cached resolved declaration (see
[Builtin source cache and mixed generation](#builtin-source-cache-and-mixed-generation));
v1 definitions use the v1 metadata emitter.

## Compiled export registry

`BuiltinExportRegistry` and `HookAbiDescriptor` are data-only tables. Production
installs exactly one export, `llamacpp@1` (see
[External export contract](#external-export-contract)). The example definitions
remain composition examples and cannot supply authority. Resolution, including a
caller-supplied `DefinitionNamespace::Builtin`, is a data operation.

Export keys consist of a builtin ID and a positive contract major. Lookup is
exact; there is no version fallback. Registry construction is private to the
loader. The synthetic registry and trusted snapshot constructors are defined only in
the export and authorization test executables and are absent from the production
library. External JSON cannot provide or replace a registry entry.

Each contract pins the policy source, declaration and dependency digests (see
[Identity serialization](#identity-serialization)), a positive policy revision,
and the complete policy digest. Each exported slot
identifies a root slot, stable operation ID or artifact key, its stage and hook
ID. Its policy binds the installed ABI revision, parameter digest, ordered hook
sequence, semantic owner digest, removal rule, slot and phase dependencies,
sealed inputs, typed mutable inputs, and allowed effects. Every hook selection
in the base must have exactly one policy. Duplicate hook IDs in one owner/stage,
uncovered selections, cyclic dependencies and contradictory data policies fail
the audit.

Every export also pins a complete operation-owner graph, including hook-free
operations. Each record contains the stable ID, operation kind, delivery, model
modes, transport, formats and format metadata, explicit request/response/handler
chains (including empty chains), removal permission, owner dependencies, sealed
owning fields and collision relationships. Audit checks this graph against the
pinned base independently of hook-slot coverage. Missing owners, changed chains,
incomplete collision relationships and dependency cycles reject.

Mutable scalar inputs declare a type, optional range, string byte bound, enum
and permitted absence. Structured input rules use the audited `Expression`
schema fragment and explicit reference roots; arbitrary policy expressions are
not supported. Literal expression payloads and reference defaults remain data.
Hook selections and operation owner semantics cannot be declared mutable.
These records are inputs to the authorizer; the registry audit alone
does not authorize an external declaration.

Identity domains are distinct:

| Identity | Domain prefix, followed by canonical JSON |
|---|---|
| Parameters | `lemonade.backend-hook-parameters.v1\n` |
| Owner semantics | `lemonade.backend-hook-owner.v1\n` |
| Operation-owner graph | `lemonade.backend-operation-owners.v1\n` |
| Mutation policy | `lemonade.backend-hook-mutation-policy.v1\n` |
| Export policy | `lemonade.backend-export-policy.v1\n` |
| Registry | `lemonade.backend-export-registry.v1\n` |
| Installed ABI metadata | `lemonade.backend-hook-abi.v1\n` |

The registry identity binds sorted export identities and the installed ABI
metadata, including implementation revisions and operation restrictions. ABI
metadata contributes to the aggregate even when the export set is empty. The
production aggregate digest is a committed literal in
`backend_definition_exports.cpp`; normal builds do not regenerate it. Test
source, definition, dependency, policy and aggregate pins are committed in
`test/fixtures/backend-v2/export.synthetic.pins.json`. Filesystem labels,
function pointers and execution defaults do not enter these identities.

The server compares every legacy executable hook registration with the exact
twelve-record legacy ABI projection before returning the installed hook table.
The complete data-only inventory contains nineteen records; the seven additional
records describe the v2 backend, install-context, runtime-options, launch/prepare,
environment, system and narrow artifact slots. These records are metadata; the
binder obtains callable targets from the separate typed-target inventory.
`hook-abi.inventory.json` pins both inventories, the ABI digest and the aggregate
for an empty export set; `external/llamacpp.pins.json` pins the production
aggregate. These audits call no hook targets. An ABI revision change requires a new
contract major for every dependent export. Incompatible slot meaning, removal
obligations, parameter shape, input surface or effects also require a new major.
A compatible implementation correction changes the implementation identity;
a compatible data update changes the base identities. Old majors can coexist
only as separately pinned and audited entries. Removing a major provides no
fallback for its children.

Exporting an existing hook adds authorization permission; it does not install a
new executable primitive. The representation 2 admission manifest advertises
export permission through the registry identity (see
[Representation negotiation](#representation-negotiation)).

## Loader authority and sealed slots

`load_v2_authority_snapshot(external_sources, limits)` owns a frozen source index
and a copy of the installed compiled registry. Its intake rejects builtin keys
and nonzero external contract numbers. Only `BuiltinCatalogLoader` constructs
`FrozenDefinitionSnapshot`; it audits every compiled export against the owned
sources. Synthetic trusted intake is compiled only into the tests.

`DefinitionAuthorizer(snapshot).authorize(leaf)` accepts an external key, never a
caller-built `ResolvedDefinition` or pure `DefinitionSourceSnapshot`. It first
runs the unchanged pure resolver, including declaration hashing, and then
checks every external layer. Success creates an immutable `AuthorizedDefinition`
containing the exact resolved object and an opaque `ResolvedAuthority`. Neither
authority nor authorized results have public constructors or JSON serializers.
Copying declaration data or selecting the builtin namespace cannot produce a
token. Each token retains its frozen snapshot, registry identity, exact resolved
object and authorization revision.

A private grant stores the builtin ID and contract major, source, declaration
and dependency digests, logical owner, stage, hook ID, ABI revision, parameter
digest and mutation policy digest. The original root and policy remain attached
through external descendants. The next layer receives only its immediate
parent's surviving grants. Removed mandatory-owner obligations remain in force,
so protected behavior cannot be recreated under a new or re-authored owner,
whether or not the hook is retained.

The private authored-value observer is part of the existing edit engine. After
pure resolution, authorization parses each frozen external envelope again and
replays its merge and ordered edits through that engine. Parsing, replay,
inspection, projections and retained grants share the resolver's remaining work
and retention budgets. The observer examines original values at schema hook
positions and direct hook-field targets, including selections overwritten by
later edits. Protected operation and artifact owner fields also reject authored
writes. Request literals remain ordinary data. Source values and local labels
never enter the authorship journal, authorization diagnostics or catalog rows.
The value-free journal alone cannot distinguish a hidden hook selection from
an ordinary overwritten value.

Final verification requires an exact inherited slot and installed ABI, sealed
parameters, owner semantics, ordered hook sequence and recursively preserved
hook provenance. Replacing an identical hook or an enclosing subtree does not
preserve provenance. Each surviving grant checks explicit sealed inputs, typed
mutable values and the remaining declaration data. Existing data is sealed by
default; the identity fields and rationale are excluded, and operations are
compared by stable ID. Inserting an unrelated operation preserves existing
slots. Mutable inputs must satisfy every retained policy that consumes them.

Removing a mandatory hook while its owner remains rejects. Removing an operation
owner requires explicit owner-removal permission and compatible slot policies.
A colliding inherited sibling is admissible only through its own audited owner
record, sealed-field provenance from the immediate parent, exact semantics and
ordered chains. Each retained hook must also retain its own exact slot grant.
A hook-free sibling needs its owner record and an audited empty chain. Sharing
a hook name never establishes owner identity.

New owners with the same public operation kind or backend endpoint reject,
including after the original owner and every hook grant have disappeared.
Endpoint comparison ignores delivery and HTTP envelope (JSON, SSE, bytes or
multipart). It establishes disjointness only for fixed, unambiguous HTTP
method/path/port triples; dynamic paths, noncanonical spellings and other
uncertain relationships get no permissive exemption. An independently audited
inherited endpoint may be dynamic. Artifact aliases with the same role continue
to reject. Owner obligations persist through all external descendants, and an
owner absent from an immediate parent cannot return.

| Action | Decision |
|---|---|
| Retain a same-kind or endpoint-sharing sibling | Allow only its separately audited surviving owner identity and exact retained grants. |
| Retain a hook-free sibling | Allow only its audited owner identity, sealed provenance and exact empty chains. |
| Remove an optional owner and retain its independent sibling | Allow when removal permission and dependencies hold. |
| Remove a protected owner and recreate its behavior under a new or re-authored owner, whether or not the hook is retained | Reject; owner removal cannot authorize a replacement. |

`Independent` slots may disappear only when all retained slot and phase
dependencies remain satisfied. Hook lists can be cleared when every removed
slot permits it; replacing a list with retained hooks re-authors those hooks.
Removing an independently removable launch hook may also remove its associated
`hook` preparation phase, as required by the pure relationship validator.

The final verifier enumerates all surviving selections after all edits and
checks the root obligations even for grants removed by an earlier external
parent. It never rebuilds a child's grants from the root export. Compatibility
attachments and serialized origin or authority controls are forbidden.
Authorization does not compile expressions, bind functions, apply executable
defaults, construct entries, validate executable support or publish a catalog.
The compiler and binder accept only the authorized token. External authorization
uses authorization revision 2.

### Builtin leaf authorization

Builtin v2 sources and leaf execution policies are separate loader-owned tables,
exposed through `backend_builtin_authorization.cpp`: the embedded sources generated
from `src/cpp/resources/backends/`, and the fixed policies in
`backend_llamacpp_policy.cpp` (`llamacpp`, `hrx`) and
`backend_active_container_policies.cpp` (`gufo`, `rocmfpx`, `halogen`, `halobox`,
`nathanw`, `ds4_rocm`). The loader audits each leaf's source, resolved declaration,
dependency closure, owner graph and slot policy pins before freezing the context.
Builtin closure contains only embedded builtin sources. Internal sources can be
composed without exporting them; only leaves with an audited execution policy can
receive a token. The shared policy record shape does not grant external export
permission.

Catalog admission mints a fresh builtin token for each admitted transaction.
`builtin_v2_definition(key)` retrieves that retained token with exact namespace
and contract-major matching. The public authorizer and source intake remain
external-only. A caller-created `ResolvedDefinition` cannot mint authority.
Builtin authorization identity revision 3 additionally binds source, builtin
policy and builtin policy-table identities.
Test-only constructors are compiled into test executables and are absent from
the production archive. Loader objects have no target, factory, service or IO
dependencies.

### Catalog admission and private candidates

`freeze_builtin_catalog()` captures the installed reservations, defaults, pins,
export registry and builtin authority context. `make_catalog_source_snapshot()`
indexes mixed v1/v2 external input with forced external origin. `admit_catalog()`
returns an immutable `AdmittedCatalog` only after every v2 source has resolved and
passed authorization and all ownership checks have passed. It creates no server
registrations; compilation, binding and publication follow in `build_backend_catalog`
(see [Startup catalog transaction and publication](#startup-catalog-transaction-and-publication)).

External IDs cannot claim builtin definition, backend, section or installation
identities, including compiled-only backends. Recipes, configuration sections and
public option names have one owner. Persisted option keys use the runtime suffix
mapping (`_backend`, `_args`, `_device`). V2 `install_recipe` and `pin_recipe` are
absent or equal the leaf recipe. An inherited explicit alias must be removed or
replaced by the child. Existing valid v1 aliases remain supported and reserve
those identities against v2 claims, independent of source order.

All sources are indexed before resolution, so forward references work. An
external v1 parent produces `unsupported_parent_version`; an absent external
parent produces `missing_parent` at `/extends/external`. A builtin without an
installed export produces `unexported_builtin`; a different available contract
produces `contract_mismatch`. Validation never searches disk or retrieves a
missing dependency.

The catalog limits include builtin sources: 1,024 definitions, 64 MiB source
bytes and 128 MiB retained logical data. Discovery bounds the selected path list
and checks file allowances before reading. Intake checks the complete source
allowance before copying. Its ledger charges owned source copies, headers and
indices, v1 compiler allowance, dependency edges, v2 source snapshots, resolver
DOMs and provenance, dependencies, authorization replay and grants, ownership
sets and identity data. The v1 compiler allowance is conservative, so logical
admission can reject before a process reaches 128 MiB RSS; this is not an RSS
promise. Per-source, chain, work and diagnostic limits still apply. Public recipe
rows also have an independent limit of 1,024.

Candidate validation replaces only a matching external ID and recipe in the
captured source set and reruns the startup pipeline: `validate_candidate_definition()`
at the admission level, and `BackendCatalog::validate()` through
`build_backend_catalog`. Every proposed graph is rebuilt and every descendant is
reauthorized. No authority is reused across snapshots. A failed parent pin,
removed dependency or changed policy rejects the entire proposal; the active
object remains immutable. An immediate-parent declaration pin does not pin
transitive dependency or policy identities.

`POST backends/validate` uses `BackendCatalog::validate()`. For v2 input the
response reports `input_schema_version: 2` and `stages` with `resolved`,
`authorized`, `catalog_admitted` and `executable`; once admission passes it also
reports `compiled` and `bound`. A candidate that completes compilation, binding
and finalization returns HTTP 200 with `valid:true`, its `definition_hash`,
`dependency_digest` and `candidate_admission_id`. Other candidates return HTTP 400
with `valid:false`, and bodies over 1 MiB return HTTP 413. A candidate is never
published. Responses allow logical identities, hashes and bounded safe diagnostic
pointers; they exclude source and resolved declarations, local labels, server
paths, command/environment values, exception text, grants and policies.

### Representation negotiation

`GET backends/schema` keeps its exact legacy body and ETag when `representation`
is omitted or is `1`. `representation=2` requests the admission view. Empty,
unknown and repeated values, including repeated identical values, return
`invalid_representation`. All four API prefixes and authentication apply.

The v2 view retains the executable `catalog_id` and adds a separate
`catalog_v2_id`, `accepted_definition_versions:[1,2]`,
`acceptance_stage:"execution_finalization"`,
`executable_definition_versions:[1,2]`, resolver/authorizer/grant revisions,
`export_registry_id` and an independently versioned `admission_manifest`. The
manifest's identity includes the v2 schema, export-registry and hook-ABI identities
and admission bounds. In the v2 view `feature_manifest_id` identifies the admission
manifest, and `legacy_feature_manifest_id` carries the legacy feature manifest
identity. Export permissions are represented by their registry identity, never by
policy bodies or grant records.

V2 recipe rows report `input_schema_version`: `2` for recipes with a v2 executable
entry, `1` for other definition-backed recipes and `null` for compiled-only
recipes. Candidates do not become recipe rows. The ETag remains the digest of the
exact serialized response, including its selected representation and recipe
filter. A legacy ETag cannot validate a v2 body.

## Immutable execution compilation

`compile_execution_definition(shared_ptr<const AuthorizedDefinition>, limits)`
produces a non-runnable `CompiledDefinition`. Raw JSON, resolver results and v1
`BackendDefinition` objects cannot enter this API. The result retains the exact
authorization token and exposes const views of a separate execution copy. It has
no backend factory, hook target, executable-valid marker or conversion to v1.

The compiler preflights the authored declaration and the additions required for
normalization before copying the declaration. Hard limits cap normalized bytes
and nodes, global expression nodes and depth, cumulative work and retained
logical storage. Caller limits can only reduce those ceilings. Accounting is
conservative and monotonic, including temporary copies and retained source
storage; it describes logical allowances rather than allocator RSS. During
catalog construction these charges also go to the transaction's shared ledger.

Only the execution copy receives metadata logging defaults, absent option and
install-case arrays, optional collections, active conditions, flag reservations
(`always`) and JSON/SSE codec defaults. Stable option IDs map to declaration-order
slots containing the public name, persisted config key, type and full contract.
Authored names, absence, provenance and source/definition/dependency hashes stay
unchanged. Private staging data moves into an actually const implementation;
no mutable JSON or instruction aliases survive publication.

Expressions compile only at schema-designated positions. `literal` and lookup
`default` payloads remain opaque. Explicit types do not coerce values. A missing
option uses its declared default; present empty strings, false, zero and null
stay present. Reference defaults apply only to absent lookups. `present` tests
existence and `coalesce` selects the first present value, including null. Launch
records preserve raw arguments, flag aliases and reservations, custom-default
stages and merge policies, optional artifacts, canonical model context floors
and all platform cwd choices. Phase checks reject facts used before their
producer. Two adapters exist: buffered `http_json` with the `json.v1` response
codec and streaming `http_sse` with the `openai_sse.v1` stream codec. Other
transport and delivery combinations fail with `unsupported_execution_feature`.

The private invocation-frame seam contains option values and runtime facts. A
frame is supplied to expression evaluation and is never retained in a compiled
declaration. No model, environment, port or effective context is resolved by
compilation. The compiler has no filesystem, process, hook, hardware or network
effects; lexical path expressions only manipulate path strings.

The domain-separated compilation identity includes authored definition and
dependency identities, symbolic hook slots, normalized semantics and
compiler/default/binding/adapter revisions. It is not an execution identity or
proof of executable validity. The compiler accepts a hook only when a surviving
sealed grant backs it.

## Typed mutable contracts and admission membership

The mutable surface has a separate closed `MutableFragmentKind` vocabulary.
An installed policy chooses an exact stable target, the permitted fields,
record and string limits, numeric bounds, finite value domains, required
records, collection permissions and typed references. JSON cannot select a
validator or grant an arbitrary subtree capability.

| Contract | Mutable data | Sealed data |
|---|---|---|
| `OptionPresentationV1` | Name, CLI flag, help and group of an existing option ID | ID, value type, binding role, UI and references |
| `OptionDefaultV1` | Typed scalar default and permitted enum, range and scalar unset constraints | Value type, fields outside the policy and outer bounds |
| `ArgvSpellingsV1` | Flag, aliases and an explicitly designated literal string value | Stable record ID, condition, reservation policy and reference source |
| `ReservedFlagsV1` | Bounded unique flag spellings | Required managed flags and aliases cannot disappear |
| `CustomDefaultsV1` | Typed default records, arguments, flags, aliases, Boolean conditions, permitted stage and merge policy | Hook grants, managed reservations and additional hidden flags |
| `DeviceSelectionV1` | Fixed backend, default device and channel data within finite domains | Selection strategy, option binding and effect capabilities |
| `EnvironmentEntriesV1` | Name-keyed child assignments and typed string values | Parent environment reads, staging destinations and other capabilities |
| `SupportRowsV1` | Closed support rows with finite backend, OS, tier, format, device, architecture and channel data | Executable operations, installer strategy and hooks |
| `InstallCasesV1` | Closed release cases, permitted repository and selectors, typed filename/version expressions, backend-keyed default versions | Strategy, hook, recipe ownership and download capabilities |
| `ContextFloorsV1` | Positive bounded floors under canonical model-type keys | Original caller options and fact-provider authority |

The vocabulary also contains `LocalExecutableV1`, the coordinated local-build
profile of the external export contract; see
[llama.cpp external contract](runtime-backends.md#llamacpp-external-contract).

Each contract establishes the shared outer envelope. Every surviving slot also
has its own surface; those restrictions intersect. A slot cannot widen the
shared limits, fields, domains, references or collection permissions. The shared
sealed projection still applies when the final hook-bearing owner is removed.
Scalar and `Expression` rules keep their own representation. Policies that use
fragment contracts include them in their canonical policy identity.

Closed record validation runs before permitted data is masked from sealed
comparisons. The observer also checks authored writes, so replacing an enclosing
launch/metadata/install subtree or an existing option/argv record cannot become
a permitted edit by preserving some final sealed values. Collection `add`,
`remove` and `clear` are separate permissions, checked against the authored
operation as well as final record membership. Clearing and re-adding identical
bytes does not bypass a denied `clear`. Required records cannot disappear.
Complete operation-owner semantics and empty hook chains stay independently
sealed; the fragment targets cannot name an operation owner.

Typed references name a specific producer field, scalar result type and
availability phase. Platform, install, declared-artifact, allocated-port and
launch references are enumerated rather than admitted by root prefix. Option
references use stable IDs. Prepare/runtime facts require their corresponding
typed provider symbol; removing the producer invalidates the reference.
Repository-phase expressions cannot consume asset-phase version facts other than
those a declaration lists in `install.repository_facts`, and install expressions
cannot consume launch facts. The compiler checks named platform/install/artifact/launch
fields and types, and records exact producer and field indices for the closed
`ModelFacts` fields under `/launch/hook/`, checking scalar types and rejecting
references before their producer phase. Arbitrary hook facts remain unsupported.
Compilation never obtains a fact value.

Admission gives each transaction a private `CatalogAdmissionTicket` and
retains it in its admitted authorization wrappers. Its private membership check
requires both ticket-object equality and the exact token-object address in that
catalog's retained maps. Identical deterministic admission digests do not grant
cross-transaction authority. A wrapper carrying the same ticket but absent from
the maps also rejects. Standalone authorization has no ticket. The ticket is
neither serialized nor used as a deterministic digest. The binder checks
the token retained by its exact compiled input through this boundary.

## Sealed symbolic compilation and immutable binding

The compiler reads surviving grants through the server-private
`AuthorityInspection` seam. Each symbolic slot retains its grant ordinal, closed
contract enum, owner kind and ID, stage, order, parameter/owner/policy identities,
ABI and implementation revisions, effects, typed input/fact indices and
required slot dependencies. Declaration traversal checks correspondence against
those grants. It cannot create authority. Owner correspondence uses the retained
authored declaration because execution defaults change normalized owner fields.
The compiler has no access to the callable inventory.

The separate binder has one public entry point:

```cpp
ExecutionBindResult bind_execution_definition(
    std::shared_ptr<const AdmittedCatalog> admitted,
    std::shared_ptr<const CompiledDefinition> compiled,
    const ExecutionBindLimits& limits = {});
```

`ExecutableDefinition` is final, has private construction and exposes only const
compiled, identity and metric views. Binding retains both exact input shared
pointers in an actually const implementation. It first charges retained context
and membership-scan work, then applies `contains_token`. Only after membership
passes does it inspect symbolic slots and the installed callable inventory.
Identical admission digests, matching-ticket clones, standalone authorization
and listed tokens with detached tickets cannot substitute for exact membership.

The ten installed targets are independently audited against their closed C++
contracts. Binding selects by the sealed slot's contract enum and checks exact
slot, ABI, implementation, effect and dependency correspondence. It never calls
the legacy `target(id, stage)` lookup. The result retains typed targets privately;
there is no public invocation or bound-target accessor. Semantic identities and
revisions determine the execution digest; addresses and admission tickets do
not enter it.

Binding defaults cap slots at 4,096, retained logical bytes at 128 MiB, work
visits at 1,048,576 and diagnostics at 100. Caller limits can only reduce these
ceilings. Checked arithmetic precharges slot storage, retained catalog/compiled
context, membership scans, dependency and expression traversal, and identity
construction. Every failure returns a null definition, including zero diagnostic
capacity. Accounting is conservative logical storage/work, not measured RSS.

`BackendDefinitionBindingTest`, `BackendDefinitionBindingBoundsTest` and
`BackendDefinitionBindingBoundaryTest` check all ten target kinds, independently
authored eleven operation chains, transaction and slot attacks, accounting order,
immutable retention and API exclusions. Dependency inspection covers production
compiler/binder/registry objects, with installed target-address references
permitted only in the registry. The same compiler, binder and adapter sources are
built separately with test-only entry counters and fail-fast effect seams.
Hook-bearing success and failure paths must satisfy
`HookBearingCompileAndBindInvokeNothing`. Production archives contain no test
injection API.

The HRX-shaped positive fixture binds an artifact slot with no runtime-options,
prepare, environment or system slots or dependent facts. After proving zero calls
during compilation and binding, it invokes all five real bound `ArtifactOps`
members with confined fake reads: metadata and labels, registration validation,
file validation, quantized path resolution and imported-file selection. Recipe
options, shared defaults, context and environment stay unchanged, with zero
runtime/system entry or service calls.

## Runtime execution

The v2 overload of `ConfiguredBackendEntry::make` accepts only a retained bound
`ExecutableDefinition`. Its private runner selects compiled operation cells and
dispatches their bound slots by index. Each invocation owns a fresh frame and a
noncopyable guard carrying executable identity, slot, owner, stage, nonce,
effects, thread, cancellation and remaining service allowance. Only the runner
can inspect bound targets in production. V1 definitions keep the v1 factory and
provider.

All ten typed contracts have confined consumers in the runner: backend
selection/device validation, install context, runtime options, model preparation,
environment, system, artifacts, both request transforms and the response
transform. Install facts are phase-specific and lazy unless the declaration
selects earlier fact timing (see [llama.cpp declaration policies](#llamacpp-declaration-policies));
environment staging uses invocation-bound sealed plans; version capture is byte-
and time-bounded; artifact reads use an approved handle inventory, including
explicit HF snapshot/blob relationships.

A separate private v2 `BackendOps` resolves runtime options without manufacturing
a v1 definition. With the default `runtime_input: preserve`, explicit empty/null
arguments and `merge_args` are preserved. Prepared sessions own their executable;
requests copy the session facts into independent frames. Buffered JSON, GET and
SSE reuse the configured server's existing forwarding callbacks, process lifecycle
and cancellation scopes. Untransformed SSE programs preserve the original body,
including raw bodies. Response transforms are restricted to the selected buffered
operation cell and never rewrite transport errors.

`BackendDefinitionRunnerTest`, `BackendRuntimeServicesTest` and
`BackendRuntimeBoundaryTest` cover the runner and its services.

## Startup catalog transaction and publication

`build_backend_catalog` creates a private transaction, admits the complete mixed
source graph, compiles every external v2 leaf and registered builtin execution
leaf, binds each compilation to its exact admission token, and finalizes every
entry and its installed adapters. Managed version coverage is checked before the
catalog becomes executable. Descendant failure returns no catalog. Candidate
validation uses this same pipeline with the active catalog's frozen builtin
context and all proposed sources; it never publishes or invokes runtime services.
Builtin operation projections read finalized entries without constructing servers.

The transaction owns a `CatalogLedger`. Private thread-local stage scopes connect
existing preallocation budget sites to that one writer; standalone compiler and
binder signatures keep their own local limits. Their public metrics
include transitive context and must not be summed. Exact-object private receipts
record dependencies already retained by the transaction. Referencing admitted,
resolved or compiled data does not charge its payload again; newly owned copies,
reference containers, indexes, normalized programs, bound slots, descriptors,
option contracts, schemas and factories reserve separate logical allowances.
A final receipt failure clears the compiler or binder result before it can escape.
Builtin leaf inventories and entry sorting also reserve storage before allocation.
Copied admission ownership sets reserve temporary storage, while shared resolver
nodes retain their existing ownership. These are conservative logical allowances,
not allocator byte counts or measured RSS. Existing conservative owned-allocation
allowances are nonrefundable; temporary reservations refund live capacity and
retain their peak counters. Traversal, replay, hashing and serialization work is
cumulative and never refunds.

Aggregate defaults are 128 MiB of owned plus live temporary allowance, an explicit
128 MiB temporary ceiling, 64 MiB of cumulative work and 4,194,304 work visits.
Each stage has independent owned, work and temporary bounds; source, depth,
expression, slot and diagnostic ceilings still apply. Public policy can only
reduce hard ceilings. The final seal requires every expected entry and no live
temporary reservation; the catalog retains the sealed ledger for its lifetime.
Runtime invocations use independent budgets.

One data-only publication coordinator serves descriptor and server readers:
`Empty -> Building -> Published`, or `Empty -> BuiltinsConsumed`. Startup enters
`Building` before discovery. Reads during construction throw instead of consuming
builtin fallback. Registry and frozen-catalog reads consume or observe the terminal state before
selecting a root, so a concurrent publication cannot pair builtin factories with
published descriptors. All throwing construction precedes commit; prepared ownership
transfers precede the single release publication event, observed with acquire
semantics. Failure rolls back to `Empty`. Publication and prior consumption both
reject replacement. Identical repeated bootstrap is idempotent. Published roots
retain entries, descriptors, specs, ops and factories for the process lifetime,
preserving the existing borrowed addresses. This is startup publication only;
these borrowed APIs do not support a live catalog swap.

Mixed catalog identity includes execution identities and the runner/service
policy revision. A catalog with no v2 executions omits both.

`BackendCatalogExecutionTest`, `BackendCatalogAccountingTest` and
`BackendCatalogPublicationTest` cover this transaction. Their explicit aggregate
dependencies include each executable and its helper libraries.

## Builtin source cache and mixed generation

`builtin_resolved_source(DefinitionKey)` is data-only. It retains an immutable
resolved declaration from the generated embedded v2 source index and requires an
exact builtin namespace, identifier and contract major. Its function-local cache
uses only the bounded source snapshot and resolver. It never reads a catalog,
consumes publication state, constructs registration seeds, installs authority or
invokes runtime services. Descriptor initializers can therefore use the accessor
before server startup, including in the CLI and across translation units.

CMake dispatches matching definitions by their envelope version. Version 1 uses
the v1 metadata emitter; version 2 maps the cached resolved declaration
into the named `inline const BackendDescriptor`. Unknown envelope versions fail
configuration. Both resource arms use the shared 8,000-byte literal splitter.
Generated source counts and byte totals partition v1 and v2, with an authoritative
union. Admission charges the v1 partition plus each indexed v2 source once and
checks equality with that union. Retained resolver, authority, compiler and binder
copies keep their independent ledger allowances.

The private builtin seed inventory carries a canonical descriptor and either a
legacy registration or a logical v2 definition identifier, plus an optional backend
selector. Freezing and entry finalization use those seeds without calling the
public registration accessor. A v2 seed is not a usable factory. The builtin-only
fallback must finalize a complete catalog before returning registrations. Entry
construction checks every descriptor field, including nested option/support data
and JSON number types, then borrows the canonical inline descriptor.
`published_descriptor()` supplies that address to catalog registrations and
`ConfiguredServer`; external entries continue publishing their own descriptor.
Publication is startup-only.

A selector seed (`halobox`, `nathanw`) must name a builtin container leaf whose
`launch.backend.fixed` equals the selector and whose sealed execution owner
permits execution. It requires a registration for the same recipe without a
selector, and its support rows join that recipe's catalog row.

The `BackendBuiltinSourceCacheTest_*` and `BackendBuiltinSourceDataTest_*`
registrations use separate generated test resources and check fresh-process
first-access orders, two translation units, complete fallback, source accounting,
field equality and address preservation through publication.

## llama.cpp declaration policies

`src/cpp/resources/backends/llamacpp.json` selects several closed policies that
other definitions leave at their strict defaults.

The environment vocabulary includes the parent keys `LD_LIBRARY_PATH`,
`CUDA_VISIBLE_DEVICES` and `__NV_PRIME_RENDER_OFFLOAD`, and a CUDA architecture
query. Providers accept enums, reject unknown enum values before reading,
and return child assignments rather than modifying the parent process.
The target preserves CUDA visibility overrides, loader ordering and absent versus
empty parent values. Repeated runtime queries remain observable, and Windows
TheRock staging runs between the second and third architecture reads through
the same sealed-capability consumer. The environment service performs a
capability-checked staging action at the point of invocation. JSON cannot supply
the staging destination.

Install policy defaults are `repository_result: repository_only` and
`fact_timing: selected_case`, with no repository facts, unmanaged backends or
fallback. The llama.cpp declaration selects `full_params`, `before_platform`,
unmanaged `system`, and install-only `vulkan` fallback. Its `repository_facts`
allowlist contains exactly `therock_version`, `rocm_asset_family` and
`cuda_architecture`. Compilation rejects missing or unused capabilities, a
capability without the bound install target, invalid fallback references,
managed/unmanaged overlap, conditional early-fact expressions and conflicting
fact requirements within a backend group. Both the typed target and its confined
service reject a repository read unless that exact fact was declared and
requested for the matching backend. The runner derives the allowlist exclusively
from the immutable compiled declaration. Listing one fact does not make other
facts available in the repository phase, and undeclared definitions get no
repository facts. The repository result uses the pinned version; the asset result
uses the resolved version. Declared selector errors are evaluated after the
declared fact timing. Empty spec aliases are accepted only for the builtin
`llamacpp@1` identity with recipe `llamacpp`.

`runtime_input: string_or_empty` is an explicit custom-argument policy. It applies
only at `runtime_options`, permits defaults after explicit empty input, treats
non-string arguments as empty and non-boolean `merge_args` as true, and leaves
other definitions' `preserve` default intact. Runtime expressions accept only
the declared DFlash and MTP facts at that stage. The consumer and compiler agree
on `/runtime/dflash` and `/runtime/mtp`.

`direct_stream_policy: llamacpp_legacy` compiles only for the builtin `llamacpp`
definition with recipe `llamacpp`. It preserves malformed mapped streams, direct
unknown endpoints and caller framing. Other definitions use `strict` (the
default), `bound_passthrough` or, for builtin container leaves,
`builtin_container_legacy`. An empty request chain preserves the original bytes,
including whitespace, malformed JSON, arrays and null; response hooks consume
error objects when declared.

The system consumer probes the version with fixed direct argv
`llama-server --version`, stdout-only capture, a 65,536-byte output cap and a
5,000-ms deadline. Cancellation and bound failures cannot produce a version. POSIX
parsing retains the first line and 255-byte limit; Windows retains full-output
parsing; nonzero child status does not discard a parsed version. Combined
stdout/stderr capture remains the `ProcessManager` default for other callers. HIP
lookup preserves override, first executable, adjacent/sibling and fixed-path
ordering with lazy eligibility. No shell or arbitrary executable is supplied by
the declaration.

The declaration also supports decision models:
`metadata.mode_capability_requirements` with the `classification` mode, and
`model_contract: llamacpp_decision_v1` with a `classification.buffered` operation
on `/v1/systemone` and the `pooling`, `batch` and `ubatch` arguments. llama.cpp
serves classification only for a model labelled `systemone` or `zero-shot`. The
contract is closed: the runner adds the rule-head and single-batch launch facts
under `/launch/hook`, the artifact consumer adds the implied rule head and the
load refusals, and `ConfiguredServer` answers `classify` and `systemone` through
`llamacpp::DecisionRuntime`. A model that is not a decision model gets the same
launch command as it would without these fields.

`test/fixtures/backend-v2/llamacpp.candidate.json` is the declaration the parity
tests run. `LlamaCppV2ProductionSwitchTest` checks that `llamacpp.json` equals it
apart from the optional `lora` artifact and its `--lora` argv record. Each of the
four `LlamaCppV2Oracle_<view>Test` registrations (`linux_x64`, `linux_arm64`,
`windows_x64`, `macos_arm64`) constructs the candidate through the resolver,
authority, compiler, binder and entry, then executes the runner over the 476
recorded cases in `test/fixtures/llamacpp-oracle/`: 66 install, 29 runtime,
321 load, 30 artifact, 24 system and six scoped-argument cases. Load comparisons
cover requested/resolved/unchanged options, failure device state, errors,
command/output policy and the complete ordered effect prefix. Artifact comparisons
cover absent/flat roots, active and older snapshots, live manifests, variant
ambiguity, import, validation and metadata. Approved-root fallback does not
authorize any path outside the service inventory, and the bounded reader keeps
the distinction between architecture metadata and string capability hints.
Scoped arguments use the common upstream scope resolver and retain the resolved
string through the runtime stage with default merging disabled.

The recorded protocol has eleven cells; the parity checks require exactly one
bound `classification.buffered` cell and compare the rest.
`test/cpp/llamacpp_decision_additions.h` names the fields added for decision
models, so the other recorded comparisons run on the declaration with exactly
those fields removed.

The recorded views carry upstream's later launch changes: the single-slot
`--parallel 1` default sits after `--ctx-size` instead of in `llamacpp_args`,
`--no-mmproj` is no longer reserved, and an inherited `CUDA_VISIBLE_DEVICES`
that is set to an empty value is respected. `LlamaCppV2UpstreamLaunchTest` covers
`parallel_requests`, `--no-mmproj` with a projector, CUDA UUID selection, the
context re-resolved after installation, the CUDA asset version and the Vulkan
`gfx950` exclusion, which the recorded corpus does not exercise.

`LlamaCppV2DeliberateDiffTest` repeats all four captures and verifies
`test/fixtures/backend-v2/llamacpp.deliberate-diffs.json`. It pins the original
cases, install pins and four view fixtures by SHA256. The single `bounded-probe`
family contains exactly 40 literal view/case/`/events`/old/new records: ten
version cases per view, produced by the bounded version probe above. The test
computes the complete raw JSON diff over all 476 records, requires equality with
the listed event replacements, checks that every record is necessary and
consumed, and requires no remaining diff. Missing, extra, duplicate, foreign,
stale and unused records fail, as does a second family. Each process uses the test
isolation scratch helper, so the five suites can run together without sharing
artifact files. These CPU fake and macro-view checks do not qualify native
Windows/macOS or real model execution.

## Builtin inheritance

`hrx.json` is a v2 child of `{"builtin":"llamacpp","contract":1}`. Its separate
`builtin:hrx@1` policy drops the parent's root slots and keeps the ten protocol
occurrences and the main artifact occurrence. HRX removes the
`classification.buffered` operation and the `pooling`, `batch` and `ubatch`
arguments, so it keeps eleven of the parent's twelve operation owners and has its
own owner-graph pin. The main artifact's owner semantics and mutation policy
digests are also pinned separately. Builtin authorization binds the policy-table
identity, so a change to any builtin leaf policy changes every builtin leaf's
authority identity.

The closed `device_assignment`, `load_log_policy` and `direct_stream_policy`
launch controls are documented in
[Runtime local backends](runtime-backends.md#builtin-v2-inheritance). A builtin
leaf execution policy cannot substitute for an external export contract.

## External export contract

Production installs exactly one export, `llamacpp@1`, defined in
`backend_llamacpp_export.cpp`: 17 slot occurrences (six root hooks, ten protocol
hook occurrences and the main artifact) and the operation-owner graph. The
registry aggregate is the committed literal in `backend_definition_exports.cpp`
and is mirrored in `test/fixtures/backend-v2/external/llamacpp.pins.json`.
Builtin leaf execution policies are a separate table and grant no export
permission.

The removal and mutation contract, the closed `LocalExecutableV1` profile, the
qualified support matrix and the remaining native/model/hardware gaps are
documented in
[llama.cpp external contract](runtime-backends.md#llamacpp-external-contract).

Artifact management has no load session, so it invokes the bound backend and
prepare producers required by the external main-artifact grant in a separate
confined frame. It never synthesizes completion or bypasses invocation guards.
Unsupported management dependency kinds fail closed.

`LlamaCppExternalForkTest` and `LlamaCppProductionForkTest` run against the
installed registry. The production-process test runs the production `lemond` and
`lemonade` binaries with `backends.d` declarations, checks that both binaries hash
the same before and after, and checks that a declaration authoring a protected
backend hook fails before publication. Its subprocess is a fake engine with a
synthetic artifact, so it establishes no real inference, model correctness,
accelerator performance or native portability.

`test/backend_v2_external_contract_sync.py write` regenerates
`test/cpp/llamacpp_external_contract.h` and
`test/fixtures/backend-v2/external/llamacpp.pins.json` from
`backend_llamacpp_export.cpp`; `check` compares them without writing.

## Container data

V2 also admits `kind: "container"`, closed image/pin and confinement policies,
explicit execution cases, artifact mount records and process-returned addresses.
A `local` declaration can mix native and container execution cases. External
definitions cannot use any of this: authorization rejects an external layer with
`kind: "container"`, `containers` or `launch.execution` with
`container_execution_unavailable`.

A builtin container leaf executes only when the loader-owned policy table also
holds a reviewed sealed execution owner whose semantics match the declaration
(identity domain `lemonade.backend-container-owner.v1\n`).
`backend_active_container_policies.cpp` appends these owners with the container
leaf policies. Authorization retains the owner separately from hook grants, and
binding rejects a container-capable builtin without a matching owner with
`container_execution_unavailable`. A declaration that is not container-capable
cannot carry an owner.

These fields compile only for builtin container leaves whose sealed owner permits
execution, and fail with `unsupported_execution_feature` elsewhere:
`direct_stream_policy: builtin_container_legacy`, `launch.pre_install_refusal`,
`launch.diagnostics`, operation request `rewrite_domain`, artifact
`checkpoint_consumer`, `model_contract: ds4_rocm_v1`, and `launch.builtin_load_log`
(which also requires `model_contract: halogen_hgn_v1`). See
[Container declarations in v2](container-definitions-v2.md) for the record
domains, pin and mount ownership, and runner behavior.

## Backend about text

Backend `about` text is not part of a definition. It lives in
`src/cpp/server/backends/backend_about.json`, keyed by recipe and backend, and
CMake attaches it to the generated descriptor, so adding or rewording it changes
no definition digest. An external definition cannot supply it.
