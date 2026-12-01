# Sputnik Reference Implementation

Language/VM release **1.1.2** follows SemVer. See the [language version contract](docs/engineering/language-version.md) for package requirements, native extensions, locks and cache policy.

[Download Sputnik](https://sputnik-lang.online/#sputnik-download) for macOS on Apple Silicon or Linux x86-64. The SDK includes the `sputnik` compiler and VM, `isputnik`, and the runtime sources for native builds.

This repository is the implementation workspace for `sputnik_unified_final_spec.md`.

Current baseline:

- implementation language: C++17;
- compiler toolchain: `clang++` by default, override with `make CXX=/path/to/clang++`;
- supported host targets for now: Linux and macOS;
- OpenSSL 1.1.1 or 3.x development headers/libraries are required for HTTP TLS;
  `pkg-config` locates them, or set `OPENSSL_PREFIX=/path/to/openssl` (macOS: `brew install openssl@3 pkg-config`);
- PCRE2 10.40+ development headers/libraries are required for Unicode regular
  expressions (`brew install pcre2` or `apt install libpcre2-dev`); `pkg-config`
  locates them, or set `PCRE2_INCLUDE_DIR` and `PCRE2_LIB_DIR`;
- LibYAML development headers/libraries are required for notebook YAML config
  codecs (`brew install libyaml` or `apt install libyaml-dev`); `YAML_PREFIX`
  overrides discovery. Notebook TOML config codecs use the vendored MIT-licensed toml++ header;
- LibArchive and zlib development headers/libraries are required for package
  distribution (`brew install libarchive` or `apt install libarchive-dev zlib1g-dev`);
  `ARCHIVE_PREFIX` overrides LibArchive discovery;
- ncurses headers/libraries are required for the bundled interactive console
  (Linux: `libncurses-dev`; macOS: supplied by Xcode Command Line Tools);
- W12 documentation sync uses only the Python 3 standard library for generated anchor-map checks;
- bytecode tooling is pure C++17 and uses the same local `clang++` toolchain.

Useful commands:

`make` builds `build/sputnik`, the interactive curses console `build/isputnik`,
and their runtime/session libraries. Both executables belong to the language
distribution; the build needs no notebook application checkout or Swift/AppKit.
Tests are opt-in: `make build-tests`, `make test` or `make conformance`.
Source files use `.s`, `.spu` (Sputnik Program Unit), or `.sputnik`; all three
extensions have identical semantics. Builds and packages share `sputnik.build.yaml` / `sputnik.build.json`.

Sputnik is a **technical preview**: language, APIs and artifact formats may change.

Run `build/isputnik` without arguments to open the interactive console; use
`build/isputnik --help` for project and non-interactive evaluation commands.
Console cells accept inline `class`, `mixin` and `def` declarations, including
constructors and calls from later cells. A buffer containing definitions runs
as ordinary Sputnik source: each Run executes the required source prefix once
in a fresh runtime and displays a result for each cell. This also applies to
`--run-sheet`; no separate module file or mode switch is required.
Its session/engine sources and tests live here. `make test-isputnik` checks the
headless backend and CLI; `make test-isputnik-tui` exercises the real curses UI
in isolated terminals. See the [shared project format](docs/engineering/notebook-project-v1.md)
and [directory dependencies](docs/engineering/notebook-dependencies-v1.md).

The graphical notebook is the separate sibling application
[`sputnik-notebook`](../sputnik-notebook/README.md). Build it there with `make`;
it uses this repository's language/runtime and shared session/engine sources.

```sh
make build
build/isputnik
make test-isputnik
make test-isputnik-tui
make test
make build/vm_net_http_tests
make test-http-tls
make conformance
make spec-sync-check
make fmt
make clean
build/sputnik tests/fixtures/run_script/main.s
build/sputnik build tests/fixtures/w14_build/src/main.s -o build/w14-main-exe
build/sputnik lex corpus/parse/lexer/basic/source.s
build/sputnik parse corpus/parse/module/basic/source.s
build/sputnik parse-expr corpus/parse/expr/postfix/source.s
build/sputnik bind corpus/bind/module/basic/source.s
build/sputnik hir corpus/hir/module/basic/source.s
build/sputnik effects-check /path/to/source.s
build/sputnik replay-check /path/to/run.sputniktrace
build/sputnik mir corpus/hir/module/basic/source.s
build/sputnik mir-dump corpus/hir/module/basic/source.s
build/sputnik mir-verify corpus/hir/module/basic/source.s
build/sputnik native corpus/bc/module/basic/source.s
build/sputnik native-dump corpus/bc/module/basic/source.s
build/sputnik native-verify corpus/bc/module/basic/source.s
build/sputnik bc corpus/bc/module/basic/source.s
build/sputnik bc-disasm corpus/bc/disasm/basic/source.s
build/sputnik build tests/fixtures/w14_build/sputnik.build.json --out-dir build/w14_build/out --cache-dir build/w14_build/cache
build/sputnik metadata /path/to/module.sputnikbc --json
build/sputnik verify /path/to/module.sputnikbc --json
build/sputnik sputnikbc-dump /path/to/module.sputnikbc
build/sputnik sputnikbc-verify /path/to/module.sputnikbc
build/sputnik sputnikbc-disasm /path/to/module.sputnikbc
build/sputnik wasm-build /path/to/plugin.sputnikwasm
build/sputnik accel-check /path/to/kernels.sputnikaccel
build/sputniktest run corpus
build/sputniktest run corpus --bundle M11
```

Documentation:

- [Vim syntax highlighting](editors/vim/README.md) and
  [VS Code extension](editors/vscode/README.md) - editor support for `.s`, `.spu`, and `.sputnik` files.
- [Sputnik cheat sheet](docs/cheat-sheet.md) - compact English syntax reference,
  everyday patterns, and notes on optional profiles and spec/compiler differences.
- [Json standard library guide](docs/stdlib-json.md) - parse/generate, JSONL,
  streaming, file I/O, and `.to_json` examples.
- [Bool parsing guide](docs/stdlib-bool.md) - strict `Bool.parse`, accepted
  spellings, errors, and shared ArgParser behavior.
- [Base64, Base64Url, and Hex guide](docs/stdlib-codecs.md) - byte/text
  codecs, strict/lenient decode modes, `Bytes`, `ByteBuffer`, and error cases.
- [Url standard library guide](docs/stdlib-url.md) - parse/build, percent
  coding, and query-map helpers.
- [System standard library guide](docs/stdlib-system.md) - command tags,
  subprocess capture, multiblock streams, async, and full native compilation.

Current matrix status:

| Slice | Status | Notes |
| --- | --- | --- |
| `W0.1`, `W0.3` | done | repo/build/test skeleton, deterministic CLI/test workflow |
| `W1.1`-`W1.4` | done | lexer + syntax-faithful parser + postfix/control-flow/module surface |
| `W2.1`-`W2.3` | done | binder, signatures, canonical diagnostics, negative corpus |
| `W3.1`-`W3.4` | done | HIR, compiled patterns, match-program bridge, closure captures, safe-nav lowering |
| `W4.1`-`W4.3` | done | `sputnik.bc.v1` container, serializer/deserializer, verifier, dump/disasm tooling |
| `W4.4` | done | HIR->bytecode covers current methods/control-flow subset, closures, debug tables, clause-method metadata, default thunks, matcher-expression and dynamic-matcher lowering for `case`, block-param prologues, pattern assignment, and class-like `CLAS` descriptors for class/mixin/superclass/include/extend |
| `W5.1` | done | frame model, registers, direct code entry, locals/moves/constants/jumps, `CALL`, closure/block invocation, returns, default-thunk materialization, and VM-side execution for ordinary function/block paths |
| `W5.2` | done | `SEND` / `SEND_DYN`, local and multi-segment `LOOKUP_CONST`, `LOAD_IVAR` / `STORE_IVAR`, `LOAD_CVAR` / `STORE_CVAR`, constructor `CALL`, runtime auto-assign for `@field` / `@@field`, class/instance dispatch with superclass/include/extend, `method_missing`, `MAKE_LIST` / `MAKE_TUPLE` / `MAKE_MAP` / `FREEZE`, matcher-oriented collection bridging, eager clause-table dispatch, monomorphic `SEND` / ivar inline-cache baseline with version guards, public world-mutation paths, and object `deconstruct` / `deconstruct_keys` pattern protocol |
| `W5.3` | done | lexical captures, `GETLAST` / `SETLAST`, pattern-fail `MatchError`, inline matcher execution for scalar/class/sequence/map `case` / `case!`, block-param prologues, pattern assignment, deferred `P_COMMIT`, `RAISE`, handler-table unwinding across VM frames, and source-backed fault traces |
| `W5.4` | done | public heap object headers, shape descriptors, slot-backed instance ivars, stable shape transitions, dead-shape guards, runtime owner method-table descriptors, and method-table observability for class/instance dispatch |
| `W6.1` | done | runtime heap allocator boundary, per-worker arena stats, object header allocation metadata, remote-free queues with owner-drain semantics, and VM allocation paths for instances, collections, maps, and closures |
| `W6.2` | done | lifecycle state machine, `destroy!` dispatch, `OBJ_DESTROY` / `OBJ_DEALLOC`, tombstone header rewrite, payload clearing for instances/collections/closures, and destroyed/deallocated access guards |
| `W6.3` | done | non-moving GC boundary, object generations, root scanning, write barriers, remembered sets, safepoint-triggered collection, caller/back-edge safepoint roots, rooted/unrooted local and shared cycles, and parallel GC smoke coverage |
| `W6.4` | done | `PinToken` registry, active pin GC roots, stale-unpin guards, nested pin scopes, exception-unwind release, opaque native handles, pinned value-buffer views, native wait cancellation poll hooks, and pinned-object lifecycle guards |
| `W7.1` | done | scheduler core with bounded worker pool, strand TLS scopes, runnable global/local queues, timer wake queue, explicit wake coalescing, and parallel strand smoke coverage |
| `W7.2` | done | task lifecycle runtime with task TLS, join/rethrow, join timeouts without auto-cancel, cooperative cancellation safepoints, waiting parent scope exit, structured child sets, and first-failure sibling cancellation |
| `W7.3` | done | concurrency runtime primitives with rendezvous/buffered `RuntimeChannel`, FIFO send/recv wait queues, explicit close and `ChannelClosedError`, shareability-gated payloads, non-reentrant `RuntimeMutex`, and seq-cst `RuntimeAtomic` |
| `W8.1` | done | `RuntimeModuleLoader` for serialized `.sputnikbc`, verifier-gated module mapping, dependency linking, deterministic init order, single-run init, missing-dependency import failures, cycle-aware `ModuleInitError`, failed-init snapshots, and sticky failed-init retry behavior |
| `W8.2` | done | runtime export-cell/import-alias materialization, live alias readiness/failure snapshots, read-only alias readiness checks, missing-export `ImportError`, dependency format/language/ABI compatibility diagnostics, re-export chain resolution, and source-mapped loader diagnostics for init faults |
| `W8.3` | done | runtime collections contract for sequence `each/map/filter_map/flat_map/select/reject/reduce/find/any?/all?/none?/first/count/group_by/to_a/lazy`, `Array` / `Set` `filter_map!`, `EmptyCollectionError` reduce guard, and deterministic `Map` keys/values/entries/map/filter_map/select/reject/transformed_values/each |
| `W8.4` | done | deterministic full conformance runner for `parse/lower/check/compile/disasm/run/load`, M1-M5 gate bundles, failure rendering, and CI one-command `make conformance` |
| `W8.5` | done | Sputnik v20.6 value-keyed `Map` / `Set` update with expression map keys, structural key normalization, `Map{}` / `Set{}` explicit constructors, `MAKE_MAP_DYN`, and symbol-key pattern matching compatibility |
| `net.http Phase 7` | done (basic) | low-level `net.http.Server` / `ServerRequest` / `ServerResponse` hook server over plaintext HTTP/1.1 and `net.tcp`; one request per accepted connection with explicit close, `net.listen` capability check, and focused loopback coverage in `build/vm_net_http_tests` |
| `W9.1` | done | optional Sputnik/Typed checker lane with `TypeTerm` parsing/canonicalization, exported callable annotation boundaries, parameter/default/return diagnostics, basic truthiness flow for `and`/`or`, strict `case!` exhaustiveness checks, runtime type-hook metadata, `sputnik typed`, and M6 typed corpus |
| `W9.2` | done | open-world runtime transactions for class/mixin reopen, instance/class method replacement, direct `include` / class-side `extend`, pre-commit kind/superclass/include-cycle validation, `open -> frozen` world state with `WorldFrozenError`, atomic rollback, and dispatch invalidation via `world_epoch` / owner versions |
| `W9.3` | done | read-only runtime reflection mirrors for package/world/class/mixin/method state, deterministic method/export/dependency ordering, source-location exposure from bytecode debug spans, and stable snapshot semantics without mutation backdoors |
| `W9.4` | done | package manifest/lock/artifact tooling with YAML/JSON `sputnik.build.*`, deterministic `sputnik.lock`, reproducible `.sputnikpkg` bundles over verified `.sputnikbc` bytes, SHA-256 dev signatures, and filesystem registry install/publish smoke |
| `W9.5` | done | open-world dev-profile hot reload as atomic package artifact swap, with package/module bytecode predecode, manifest identity checks, ABI/profile/export surface and selector/arity compatibility guards, frozen-world rejection, rollback on failed swap, and `world_epoch` dispatch invalidation |
| `W10.1` | done | advanced concurrency runtime with explicit `RuntimeMoveSlot` ownership transfer for channel/select boundaries, moved-from `MovedValueError` guards, fair-ish `runtime_select` recv/send arms with timeout/else behavior, and structured-task supervisor policies `cancel_scope`, `one_for_one`, `one_for_all`, and `rest_for_one` |
| `W10.2` | done | `sputnik.io` awaitable/readiness runtime bridge with `RuntimeAwaitable`, awaitable-compatible `runtime_select` arms, timeout/failure/cancellation states, and native wait integration through active W6.4 pin tokens |
| `W10.3` | done | `sputnik.mir.v1` optimizer IR with HIR-to-MIR lowering, SSA value/block validation, deterministic JSON/text dumps, `mir`/`mir-dump`/`mir-verify` CLI, and pass harness phase/invalidation checks |
| `W10.4` | done | `sputnik.native.v1` native/JIT metadata backend over MIR+bytecode with frozen-world assumptions, runtime call stubs, JIT patchpoint descriptors, allocation/call/back-edge root maps, exception/safepoint maps, `native`/`native-dump`/`native-verify` CLI, and frozen runtime trampoline execution with stale-assumption bytecode fallback |
| `W10.5` | done | `sputnik.image.v1` frozen image builder with reproducible `.sputnikimg` artifacts over signed `.sputnikpkg` payloads, embedded native metadata summaries, freeze-analysis verification, `image-build`/`image-inspect`/`image-verify` CLI, and runtime load that installs the frozen-world/reload barrier |
| `W11.1` | done | `sputnik.capabilities.v1` manifest/profile baseline with `[capabilities]` parsing, canonical capability taxonomy and alias normalization, `CAPS` bytecode metadata, package/image propagation, host grant resolution, `CapabilityError` runtime checks, and `capabilities-check` CLI |
| `W11.2` | done | `sputnik.effects.v1` callable effect rows with `!{...}` parser/binder/HIR preservation, typed/effects summaries and subset diagnostics, `EFCT` bytecode metadata, package/image/reload propagation, `EffectViolationError` runtime checks, and `effects-check` CLI |
| `W11.3` | done | `sputnik.replay.v1` observability/replay baseline with canonical event families, `OBSV`/`RPLY` bytecode metadata, deterministic `.sputniktrace` serialization, runtime trace recording and replay divergence checks, plus `replay-check` / `trace-inspect` CLI |
| `W11.4` | done | `sputnik.data/schema.v1` metadata-first schema/dataframe baseline with schema definitions, compatible migration validation, record codec checks, table/query-plan fingerprints, column dependency metadata, `SCMA`/`TABL` bytecode sections, runtime mirror/validation hooks, plus `schema-check` / `table-explain` CLI |
| `W11.5` | done | `sputnik.wasm/accelerator.v1` metadata-first Wasm component and accelerator baseline with frozen-world component interface validation, capability/effect boundary metadata, restricted accelerator kernel descriptors, `WASM`/`ACCL` bytecode sections, runtime mirror/validation hooks, plus `wasm-build` / `accel-check` CLI |
| `W11.6` | done | `sputnik.modern-profiles.v1` metadata-first AI-agent tooling/contracts/privacy/workflow baseline with semantic symbol graph and explain JSON, structured patch/provenance validation, contract/property descriptors, privacy label/policy/lineage checks, durable workflow step/history idempotency validation, `AGNT`/`CNTR`/`PRIV`/`WFLW` bytecode sections, runtime mirror/validation hooks, plus `symbols` / `explain` / `patch-check` / `provenance-audit` / `contract-check` / `privacy-check` / `workflow-check` CLI |
| `W12` | done | documentation/spec sync baseline with generated anchor map, v20.1 changelog, migration notes, implementation status dashboard, local Markdown link checks, and `make spec-sync-check` |
| `W13` | done | compiler-contract closure slice with W13 source/comment/numeric/range rules, prelude/runtime-error/token registry updates, top-level module-cell pre-scan, `in`/`and`/`or` lowering, bytecode verifier operand/range/dataflow checks, runtime UNINIT guards, unified `CALL` packet/object-call dispatch, structured source traces, and focused lexer/parser/binder/HIR/emitter/bytecode/VM tests |
| `W14` | done | build/bootstrap/conformance closure with `sputnik.build.v1` manifests, `sputnik build`, deterministic `.sputnikbc` output, incremental cache keys, B2 stdlib bootstrap metadata/ABI hashes, `PROF` profile feature metadata, unsupported-profile loader rejection, CLI fixture smoke, and M11 compile/load/run conformance bundle |
| `W15` | done | native-readiness metadata closure with explicit `slowpath_table` entries for runtime/reflective stubs, invalidation-to-bytecode fallback metadata, exception-edge safepoint/root maps, hardened `native-verify` checks, and frozen-image readiness summary verification |

The current implemented frontend slices cover `W0.1`, `W0.3`, `W1.1`-`W1.4`,
`W2.1`, `W2.2`, the pattern/frontend contract for `W3.1`-`W3.4`, and the
artifact/container baseline for `W4.1`-`W4.4` from the implementation matrix:

- repo/build/test skeleton;
- deterministic lexer token stream with source spans;
- `sputnik <file.s>` compiles and runs a single Sputnik source file;
- `sputnik lex <file>` JSON token dump;
- Pratt expression parser for precedence, assignment, inline conditionals,
  conditional collection elements, syntax-faithful postfix chains, safe
  navigation, bare calls, and one-line block suffix chain boundaries;
- module parser for package/import/export, def/class/class_method/mixin,
  clause-style `def`, unambiguous simple many-def sugar, include/extend,
  declaration-only empty bodies, expression statements, pattern assignment, and control-flow forms
  (`if`, `unless`, `case`, loops, `break`);
- `sputnik parse <file>` `sputnik.ast.v1` JSON dump;
- `sputnik parse-expr <file>` `sputnik.ast.v1` JSON dump;
- `sputnik bind <file>` `sputnik.bind.v1` JSON dump for lexical scopes, bindings,
  signature descriptors, references, exports, clause/case pattern locals,
  block-param patterns, pattern assignment binders, pin references, and
  matcher-expression references;
- `sputnik typed <file>` `sputnik.typed.v1` JSON dump for optional Sputnik/Typed
  boundary checks, normalized `TypeTerm` parameter/return hooks, inferred
  return summaries, exported callable annotation enforcement, and typed
  diagnostics;
- `sputnik hir <file>` `sputnik.hir.v1` JSON dump with `HModule`, procedure
  table, declarative items, control-flow, structured `Pat*` source patterns
  plus `HCompiledPattern` matcher IR and deterministic `match_program` for
  clause-style `def`, `case`, block-param patterns, and pattern assignment,
  including `PatMatcherExpr`, `PatList`, sequence-rest hints, normalized
  `deconstruct` / `deconstruct_keys` hints, map-rest runtime hints, dynamic
  matcher explicit-binding metadata, canonical safe-nav null-guards,
  reflective `send(...)` lowering, inline block closures, and explicit closure
  captures;
- `sputnik mir <file>`, `sputnik mir-dump <file>`, and `sputnik mir-verify <file>`
  for `sputnik.mir.v1` HIR-to-MIR lowering, SSA/block validation, deterministic
  JSON/text dumps, and pass harness metadata for future optimizer phases;
- `sputnik native <file>`, `sputnik native-dump <file>`, and
  `sputnik native-verify <file>` for `sputnik.native.v1` W10.4 native/JIT
  metadata over verified bytecode and MIR, including call stubs, patchpoints,
  conservative root maps, exception maps, safepoint maps, and frozen-world
  assumptions;
- `sputnik image-build <sputnik.build.yaml> <out.sputnikimg>`,
  `sputnik image-inspect <file.sputnikimg>`, and
  `sputnik image-verify <file.sputnikimg>` for `sputnik.image.v1` W10.5 frozen
  images that embed reproducible package bytes, native metadata summaries,
  freeze-analysis records, and package signature verification hooks;
- `sputnik capabilities-check <sputnik.build.yaml> [--grant <cap[=target]>...]` for
  `sputnik.capabilities.v1` W11.1 manifest preflight, host grant intersection,
  denied-capability JSON diagnostics, and path-scoped capability checks;
- `sputnik effects-check <file>` for `sputnik.effects.v1` W11.2 callable effect
  summaries, pure-boundary validation, and deterministic `FX0001`/`FX0003`
  diagnostics;
- `sputnik replay-check <file.sputniktrace>` and
  `sputnik trace-inspect <file.sputniktrace>` for `sputnik.replay.v1` W11.3
  deterministic trace envelope validation and JSON inspection;
- `sputnik schema-check <file.sputnikschema>` and
  `sputnik table-explain <file.sputniktable>` for `sputnik.data/schema.v1` W11.4
  schema/migration validation, record codec checks, and table query-plan
  fingerprints;
- `sputnik wasm-build <file.sputnikwasm>` and
  `sputnik accel-check <file.sputnikaccel>` for `sputnik.wasm/accelerator.v1`
  W11.5 frozen component boundary validation, capability/effect metadata, and
  restricted accelerator kernel checks;
- `sputnik symbols <file>`, `sputnik explain <file> --span <line>:<column>`,
  `sputnik patch-check <file.sputnikmodern>`,
  `sputnik provenance-audit <file.sputnikmodern>`,
  `sputnik contract-check <file.sputnikmodern>`,
  `sputnik privacy-check <file.sputnikmodern>`, and
  `sputnik workflow-check <file.sputnikmodern>` for `sputnik.modern-profiles.v1`
  W11.6 semantic symbol/explain output, structured patch and provenance
  validation, contract/property descriptors, privacy/lineage policy checks, and
  durable workflow history/idempotency checks;
- `sputnik build <sputnik.build.json>` for W14 multi-module build manifests,
  deterministic `.sputnikbc` emission into an output directory, cache-keyed
  incremental rebuilds, B2 stdlib bootstrap metadata, stdlib ABI dependency
  pinning, required/optional/forbidden profile feature metadata in `PROF`, and
  a root native executable sidecar by default (`--target bytecode` keeps the
  bytecode-only path);
- `sputnik run <file.s|sputnik.build.yaml|sputnik.build.json|file.sputnikbc>` for
  explicit interpreted execution; manifest inputs compile and link their full
  module graph before entering the bytecode VM. Manifest native extensions use
  their Sputnik fallback bodies by default; `--grant ffi` explicitly permits
  compiling them as a temporary `.dylib`/`.so`, validating and loading that
  shared package into the same VM process, and calling its registered thunks.
  The alias grants both `ffi.load` and `ffi.call`; either operation can instead
  be granted separately and scoped to an extension/symbol. Other `--grant`
  values supply host capabilities, and program arguments follow `--`;
- `sputnik build <file.s>` for single-file native executables generated from
  eligible bytecode through the `cpp-bytecode-direct-v1` backend, with verified
  VM fallback for unsupported bytecode and explicit
  `--target bytecode-wrapper` for the legacy embedded-wrapper path. Source and
  manifest builds default to just the executable; intermediate C++, objects,
  reports and LLVM files are removed automatically, including on failure;
- `sputnik emit-cpp <source|manifest> [-o program.cpp]` to inspect the generated
  C++ without invoking a C++ compiler. `build --target native-debug` explicitly
  retains intermediate files and a compilation report for backend debugging;
- `sputnik metadata <file.sputnikbc> --json` and
  `sputnik verify <file.sputnikbc> --json` as the public `.sputnikbc` artifact
  inspection/verification surface, with structured verifier JSON for corrupted
  bytecode files;
- `make spec-sync-check` for the W12 documentation/spec-sync gate, validating
  the generated [anchor map](docs/engineering/spec-anchor-map-v1.md), local
  Markdown links, the [v20.1 changelog](spec/changelog/v20.1.md),
  [migration notes](docs/engineering/migration-notes-v20.1.md), and the
  [implementation status dashboard](docs/engineering/implementation-status-v1.md);
- binder diagnostics for exports/import writes/duplicates, wildcard misuse,
  placeholder misuse, structural pattern validation including bare matcher
  misuse, forbidden dynamic-pattern contexts, dynamic matcher self-reference,
  and default-expression preflight;
- shape-only `frontend/binder` helpers for extracting parsed call-site shape and for ordinary signature call preflight, explicit positional/keyword bind with `MISSING` slots, default-order planning, and delayed auto-assign buffers;
- `sputniktest run <path>` corpus runner for lex, expression-parse, module-parse, bind/check, optional typed checks, HIR/lower, bytecode compile/disasm, VM run, loader load, diagnostic fixtures, deterministic discovery, focused mismatch rendering, and `--bundle M1..M6/M11` milestone gates;
- `sputnik.bc.v1` typed schema, canonical `.sputnikbc` serializer/deserializer, structural verifier skeleton, JSON dump, and deterministic text disassembly for the current bytecode subset;
- `sputnik bc <file>` and `sputnik bc-disasm <file>` HIR-to-bytecode emitter path for current supported methods/classes/control-flow subset, including clause-method metadata in `BcMethod.clause_table` with dedicated emitted clause pattern probe code, `default_thunk_ids[]`, `type_hook_ids[]` metadata for annotated parameter/return boundaries, `PATS` binding descriptors, matcher-expression and dynamic-matcher bridge lowering for `case`, static pattern-opcode lowering for block-param prologues and pattern assignment, and path-based `CLAS` descriptors for class/mixin owners with preserved superclass/include/extend metadata;
- `runtime/vm` execution baseline for verified `BcCode` in unit tests: frame stack, register file, `last_result`, branches, direct entry, closure capture materialization, closure `CALL`, constructor `CALL`, eager clause-table method dispatch, scalar and collection `SEND` / `SEND_DYN`, `RAISE` / handler-table unwinding, inline matcher execution without AST-walk fallback, slot-backed instance shapes, stable runtime method tables, W6.1 heap allocation boundary for objects/arrays/closures, W6.2 lifecycle tombstones, W6.3 non-moving GC boundary, W6.4 pinning/native-handle boundary, W9.2 atomic open-world transactions/freeze guards, W9.3 immutable reflection mirror snapshots, W9.5 atomic package hot-reload swaps, W10.1 advanced concurrency primitives, and W10.2 awaitable readiness bridge;
- `runtime/vm` W6.1-W6.4 memory baseline with `RuntimeHeap`, worker scopes, per-worker arena counters, object allocation ids, remote-free enqueue/drain semantics, safepoint drain hooks, allocation-heavy smoke coverage, lifecycle state transitions, tombstone payload release, destroyed/deallocated access guards, object generations, root scanning, write barriers, remembered sets, caller/back-edge safepoint roots, rooted/unrooted local and shared cycles, parallel GC smoke coverage, active pin roots, stale-unpin guards, nested pin scopes, exception-unwind release, opaque handles, pinned value-buffer views, native wait cancellation polling, and pinned-object lifecycle guards;
- `runtime/vm` W7.1 scheduler core with `RuntimeScheduler`, `RuntimeStrandScope`, current strand/worker TLS introspection, runnable global/local queues, timer-backed sleeping strands, explicit wake coalescing, deterministic idle waits, and parallel strand smoke coverage;
- `runtime/vm` W7.2 task runtime with `spawn_task`, task TLS/cancellation polling, `join_task` failure propagation and timeout results, cooperative cancellation safepoints, waiting scope-exit parents, structured child snapshots, first-failure propagation, and sibling cancellation coverage;
- `runtime/vm` W7.3 concurrency base with `RuntimeChannel` rendezvous/buffered modes, FIFO blocking send/recv queues, explicit `close()`, `ChannelClosedError`, timeout/cancellation-aware blocking results, recursive shareability checks for channel payloads, non-reentrant `RuntimeMutex`, and seq-cst `RuntimeAtomic`;
- `runtime/vm` W10.1 advanced concurrency runtime with explicit `RuntimeMoveSlot` moved-from guards, move-aware `RuntimeChannel::send`, receiver-side adoption of moved confined graphs, `runtime_select` recv/send/moved-send arms with timeout and else semantics plus rotating ready-arm selection, and structured-task supervisor policies exposed through `RuntimeTaskOptions`;
- `runtime/vm` W10.2 `sputnik.io` awaitable bridge with `RuntimeAwaitable` pending/ready/failed/cancelled states, awaitable select arms, bounded await/poll behavior, scheduler-task cancellation propagation, and native wait completion/cancellation/failure paths backed by active W6.4 pin tokens;
- `optimizer/mir` W10.3 MIR/SSA baseline with one MIR function per HIR
  procedure, explicit basic blocks, `%vN` SSA values, phi nodes for `HIf`
  expression results, loop/control-flow terminators, structural SSA validation,
  deterministic dumps, and pass pipeline phase/invalidation records;
- `optimizer/native` W10.4 native/JIT readiness layer with one
  `NativeCodeObject` per `BcCode`, bytecode-trampoline machine-code payloads,
  reflective slow stubs for dynamic dispatch/type/pattern hooks, call/ivar IC
  patchpoint descriptors, allocation/call/back-edge root maps,
  exception/safepoint maps, and recorded world-epoch/method-table assumptions,
  plus `runtime/native_bridge` frozen execution, native trampoline heap-root
  preservation, and stale-assumption bytecode re-entry;
- `frozen/image` and `runtime/frozen_image` W10.5 frozen-image path with
  deterministic `.sputnikimg` serialization, package/native digest checks,
  bytecode/native verification, explicit freeze-analysis records, runtime
  `RuntimeWorld` load with an immediate freeze barrier, native binding to the
  frozen world mirror, and package hot-reload rejection after image load;
- `profile/capabilities`, `.sputnikbc` `CAPS`, and `runtime/vm` W11.1
  capability baseline with deny-by-default manifest requests, host-grant
  resolution, prefix-scoped resource targets, package/image propagation, and
  `CapabilityError` runtime preflight for host operations;
- `profile/effects`, callable `!{...}` rows, `.sputnikbc` `EFCT`, and
  `runtime/vm` W11.2 effects baseline with declared/observed row validation,
  HIR/checker summaries, package/image/reload propagation, and host-enforced
  `EffectViolationError` checks;
- `profile/replay`, `.sputnikbc` `OBSV`/`RPLY`, and `runtime/vm` W11.3
  observability/replay baseline with canonical event validation, deterministic
  event ids/virtual timestamps, `.sputniktrace` digest serialization, and
  `ReplayDivergenceError` comparison for runtime replay;
- `profile/data`, `.sputnikbc` `SCMA`/`TABL`, and `runtime/vm` W11.4
  schema/dataframe baseline with schema definition and migration validation,
  record codec checks, stable query-plan fingerprints, column dependencies,
  and runtime mirror/validation exposure;
- `profile/wasm_accel`, `.sputnikbc` `WASM`/`ACCL`, and `runtime/vm` W11.5
  Wasm/accelerator baseline with frozen component interface validation,
  capability/effect boundary metadata, restricted kernel descriptors, and
  runtime mirror/validation exposure;
- `profile/modern`, `.sputnikbc` `AGNT`/`CNTR`/`PRIV`/`WFLW`, and `runtime/vm`
  W11.6 modern profile baseline with semantic symbols/explain, patch
  provenance, contracts/properties, privacy lineage, durable workflow history,
  and runtime mirror/validation exposure;
- `runtime/vm` W8.3/W8.5 collections contract with closure-block execution for eager sequence `each/map/filter_map/flat_map/select/reject/reduce/find/any?/all?/none?/first/count/group_by/to_a/lazy`, mutating `Array` / `Set` `filter_map!`, deterministic `EmptyCollectionError` for empty `reduce` without init, ordered `Map#keys/#values/#entries/#map/#filter_map/#select/#reject/#transformed_values/#each`, and v20.6 value-keyed `Map` / `Set` semantics;
- `runtime/module_loader` W8.1-W8.2 dependency loader with serialized `.sputnikbc` decode/verify on every load path, deterministic dependency linking, dependency-before-dependent module init, single-run init snapshots, sticky failed-init/cyclic-init retries, missing dependency/export `ImportError`, cycle-aware `ModuleInitError`, live export-cell/import-alias snapshots, read-only alias readiness checks, dependency ABI/version diagnostics, re-export chain resolution, and source-mapped VM fault propagation for failed module init;
- `runtime/module_loader` W14 profile gate for `PROF` required/optional/forbidden
  features, rejecting unsupported required host profiles before module init with
  `UnsupportedProfileError`;
- `package/package` W9.4 package tooling with YAML/JSON `sputnik.build.*` parsing,
  deterministic `sputnik.lock` rendering, reproducible signed `.sputnikpkg`
  artifacts, artifact verify/inspect JSON, and filesystem registry
  install/publish smoke helpers exposed through `sputnik package-*`;
- `runtime/vm` W9.5 dev-profile package hot reload through
  `RuntimeWorld::reload_package_artifact`, with whole-artifact predecode,
  manifest identity and public ABI/export/arity compatibility guards,
  frozen-world rejection, failed-swap rollback, and dispatch invalidation;
- `runtime/vm` W13 runtime closure with frame initialized-bit tracking,
  `NameError` for uninitialized local/module-cell reads, shared `CallPacket`
  decoding for `CALL`, closure/class/object-with-`call` dispatch, call-cache
  shape guards over positional count, canonical keyword shape, block presence,
  world epoch, and method version, plus structured trace frames carrying module
  id, byte/line/column spans, and generated-span kind;
- early token, prelude, runtime-error, bytecode section, opcode, and diagnostic
  registries plus engineering notes.

HTTP supports both `http://` and `https://`. HTTPS verifies the certificate chain
and URL hostname (including IP SANs), sends SNI for DNS names, and uses TLS 1.2
or newer with HTTP/1.1 ALPN. Both VM and native executables use the same TLS IO.
See [HTTP TLS](docs/engineering/http-tls.md) for configuration and full native examples.
