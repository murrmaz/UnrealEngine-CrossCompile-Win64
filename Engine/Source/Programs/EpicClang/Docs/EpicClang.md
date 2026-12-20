# EpicClang Toolchain

Last updated: 2026-12-07

EpicClang is Epic's customized Clang/LLVM toolchain. It is an otherwise-normal
build of Clang, LLD, clangd, and compiler-rt from a pinned upstream LLVM release,
with a small series of patches applied on top and a body of out-of-tree source
that implements Epic-specific compiler features. This document covers how its
sources and patches are organized and how `build.go` builds, tests, and deploys
it.

The build supports several LLVM versions, listed in `allLLVMVersions` in
`Scripts/cmd/build/build.go`, sharing the out-of-tree sources and lit tests.
Versions with `deployToP4` set are deployed to P4. Some versions have a PGO
profile and some do not.

These features are hosted here.

- **AutoRTFM** is the transactional-memory compiler instrumentation. See
  [AutoRTFM.md](AutoRTFM.md).
- **EpicTSAN** is the lightweight memory-access instrumentation used for race
  detection. See [EpicTSAN.md](EpicTSAN.md).
- **Unreal Engine convention diagnostics** are the two warning groups below.
- **libFuzzer coverage records** let a fuzzing session take its seed corpus's
  coverage from a file rather than by running every input. See
  [libFuzzer Coverage Records](#libfuzzer-coverage-records).

`-Wunreal-engine-symbol-export` flags declarations that do not follow the
symbol-export convention for code shared across a DLL or shared-library
boundary, such as a whole class exported where individual members would do, or a
member carrying an export annotation it does not need.
`-Wunreal-engine-minimal-api` flags a reflected type (one declared with
`UCLASS`, `USTRUCT` or `UINTERFACE`) that is exported without the `MinimalAPI`
specifier, which inflates the module ABI. The `-Wunreal-engine` umbrella group
enables both. The hooks live in `0006-Export-diagnostics.patch`, which calls
into `Source/clang/Diagnostics/SymbolExport.cpp` and `MinimalApi.cpp` from
`Sema::Initialize` and `Sema::ActOnTagFinishDefinition`, and the tests are under
`Lit/Diagnostics/`.

The conventions for comments, documentation and test layout across the whole
tree are in [StyleGuide.md](StyleGuide.md).

## Table of Contents

- [EpicClang Toolchain](#epicclang-toolchain)
  - [Table of Contents](#table-of-contents)
  - [Overview](#overview)
  - [Out-of-Tree Sources and LLVM Patches](#out-of-tree-sources-and-llvm-patches)
  - [libFuzzer Coverage Records](#libfuzzer-coverage-records)
  - [Known Mangling and Demangling Bugs](#known-mangling-and-demangling-bugs)
    - [Clang's Itanium Mangler](#clangs-itanium-mangler)
    - [Clang's MSVC Mangler](#clangs-msvc-mangler)
    - [LLVM's Itanium Demangler](#llvms-itanium-demangler)
  - [Building the Compiler](#building-the-compiler)
    - [Prerequisites](#prerequisites)
    - [Basic Usage](#basic-usage)
    - [Actions](#actions)
    - [Running Specific Tests](#running-specific-tests)
    - [Flags](#flags)
    - [What the Build Does](#what-the-build-does)
    - [Building on a Mac](#building-on-a-mac)
    - [Building on Horde](#building-on-horde)
      - [Landing a compiler change](#landing-a-compiler-change)
    - [Directory Layout](#directory-layout)
    - [PGO (Profile-Guided Optimization)](#pgo-profile-guided-optimization)
    - [Working on LLVM Source Changes](#working-on-llvm-source-changes)
    - [Adding an LLVM Version](#adding-an-llvm-version)
  - [Linux Toolchain](#linux-toolchain)
    - [Sysroots](#sysroots)
    - [C++ Standard Library](#c-standard-library)
    - [Bundles](#bundles)
    - [Distribution through AutoSDK](#distribution-through-autosdk)
    - [Adding a Sysroot Generation](#adding-a-sysroot-generation)
  - [Command-Line Tools](#command-line-tools)
    - [Symbolizing Crashes](#symbolizing-crashes)
    - [Why go.mod and go.work](#why-gomod-and-gowork)

---

## Overview

EpicClang is built and deployed as a single toolchain. Each build produces the
compiler driver, the language server, and the linker for a given host platform,
together with the compiler-rt runtime libraries for every supported target
architecture.

The toolchain is built for several **host** platforms (the machine the compiler
binaries run on) and ships compiler-rt runtimes for several **target**
platforms (the platform the compiled code runs on). Each host OS root carries
the runtimes for its own OS's targets.

| Host | Built on | Targets (compiler-rt) |
|------|----------|-----------------------|
| Windows x64 | Windows x64 | `x86_64-pc-windows-msvc`, `aarch64-pc-windows-msvc`, `x86_64-unknown-linux-gnu`, `aarch64-unknown-linux-gnueabi` |
| Windows arm64 | Windows x64 | (same four target triples) |
| Linux x64 | Windows x64 | (same four target triples) |
| Linux arm64 | Windows x64 | (same four target triples) |
| macOS arm64 | arm64 Mac | macOS arm64 and x86_64 |
| macOS x64 | arm64 Mac | (same as macOS arm64) |

The Windows x64 machine builds every host except macOS, cross-compiling all but
its own. The macOS hosts and the Darwin runtimes need Xcode's tools and the
macOS SDK, so an arm64 Mac builds them, cross-compiling the x64 host. Each
machine builds and deploys only its own set of hosts, and the
[EpicClang BuildGraph](#building-on-horde) joins the two sets into one
changelist.

The per-host binaries produced by the build are:

- `EpicClang-cl.exe` on Windows, and `EpicClang++` on Linux and macOS, are the
  compiler driver.
- `EpicClangd.exe` / `EpicClangd` — the language server (with AutoRTFM
  hover/inlay support). Not shipped from a PGO-instrumented build.
- `clang-tidy` — the linter that the coding standards checks in
  `Engine/Extras/clang-tidy` run. It comes from clang-tools-extra, so like the
  language server it is not shipped from a PGO-instrumented build.

Alongside them, every host ships the following LLVM utility programs, under
their upstream names and with the host's executable suffix:

- `clang-format` — the source formatter.
- `lld-link` and `ld.lld` — both linker drivers.
- `llvm-ar` — the archiver.
- `llvm-cov`, `llvm-profdata` — the coverage and profile tools.
- `llvm-objcopy`, `llvm-strip` — the object copier and the stripper.
- `llvm-objdump` — the object disassembler and dumper.
- `llvm-readobj`, `llvm-readelf` — the object and ELF file readers.
- `llvm-pdbutil` — the PDB inspector.
- `llvm-dwp` — the DWARF package tool, which merges the `.dwo` files produced by
  split DWARF builds into a single `.dwp`.
- `llvm-symbolizer` — the symbolizer that turns addresses into function names
  and source locations. The compiler-rt sanitizer runtimes invoke it to
  symbolize their reports.
- `llvm-cxxfilt`, `llvm-undname` — the Itanium and MSVC demanglers, which
  AutoRTFM coverage indexing invokes to name the functions behind coverage
  flags.

`llvm-strip` and `llvm-readelf` are the upstream tool aliases, so they are
byte-identical copies of `llvm-objcopy` and `llvm-readobj` that dispatch on the
name they are invoked under.

All substantive feature code lives out-of-tree; the changes to upstream
LLVM/Clang are kept to a minimal set of hooks delivered as patches (see
[Out-of-Tree Sources and LLVM Patches](#out-of-tree-sources-and-llvm-patches)).

---

## Out-of-Tree Sources and LLVM Patches

The implementation of every hosted feature lives under
`Engine/Source/Programs/EpicClang/Source/`, split into `clang/`, `llvm/` and
`compiler-rt/` subtrees with a per-feature subdirectory beneath each (for example
`Source/clang/AutoRTFM/`, `Source/llvm/AutoRTFM/`, `Source/llvm/EpicTSAN/`,
`Source/clang/Diagnostics/` and `Source/compiler-rt/fuzzer/`). Each feature's own
design document lists its specific files.

The changes to upstream LLVM/Clang are minimal hooks delivered as a series of
git format-patch files under `Engine/Source/Programs/EpicClang/Patches/LLVM<N>/`.
Each file carries the hooks for one feature rather than one change, so a
feature's patch grows as the feature does. A newer version's series drops
patches whose fix is upstream, so patch numbers can differ between versions.
The table below shows the LLVM 23 series.

| Patch | Purpose |
|-------|---------|
| `0001-AutoRTFM-core.patch` | AutoRTFM frontend, IR, and pass hooks |
| `0002-AutoRTFM-clangd.patch` | Clangd hover / inlay-hint integration for AutoRTFM |
| `0003-Reproducible-builds.patch` | Reproducible-build fixes |
| `0004-EpicTSAN.patch` | EpicTSAN frontend hooks and pass registration |
| `0005-UBA-support.patch` | Unreal Build Accelerator support |
| `0006-Export-diagnostics.patch` | The Unreal Engine symbol-export and MinimalAPI convention diagnostics |
| `0007-Workaround-VS2026-this-Debugger-Bug.patch` | Workaround for a Visual Studio 2026 debugger bug displaying `this` |
| `0008-Split-long-CodeView-build-info-command-lines.patch` | Spreads an over-long recorded command line across CodeView records instead of truncating it |
| `0009-Install-custom-libcxx-without-the-POSIX-env-binary.patch` | Lets compiler-rt install its private libc++ on a Windows host, which has no `env` |
| `0010-Allow-selecting-a-linker-for-libFuzzer-s-partial-lib.patch` | Lets the libFuzzer partial link pick a linker, which a Windows host must do |
| `0011-Demangler-fixes.patch` | Lets `llvm-undname` demangle C++20 class-type and other structural non-type template arguments, and `llvm-cxxfilt` demangle generic lambdas in functions that are not inline, constructor and conversion operator templates named by a substitution, and `char8_t`, `char16_t` and `char32_t` literals |
| `0012-Avoid-lazy-PLT-binding-for-PreserveMost-and-Preserve.patch` | Forces ELF calls to non-DSO-local `PreserveMost`/`PreserveAll` functions through GOT slots instead of lazy PLT stubs on x86-64 and AArch64 |
| `0013-Add-autortfm_arg_must_be_enabled-parameter-attribute.patch` | Adds `[[clang::autortfm_arg_must_be_enabled]]` parameter attribute and Sema hooks to enforce that callable arguments (function pointers, member function pointers, lambdas) are not AutoRTFM-disabled |
| `0014-Add-coverage_records-flag-to-libFuzzer.patch` | Adds libFuzzer's `-coverage_records` flag. See [libFuzzer Coverage Records](#libfuzzer-coverage-records) |
| `0015-Make-UBSan-CXX-runtime-CRT-agnostic-on-Windows.patch` | Makes `clang_rt.ubsan_standalone_cxx.lib` CRT-agnostic on Windows so `/MD` targets can link with `-fsanitize=undefined` |
| `0016-Suppress-dead_on_return-on-indirect-parameters-in-Au.patch` | Suppresses `dead_on_return` on eligible indirectly passed by-value parameters when AutoRTFM is enabled |

The out-of-tree `.cpp` files are compiled into the LLVM/Clang libraries by
listing them in the patched `CMakeLists.txt` of the library each belongs to
(`llvm/lib/Transforms/Instrumentation`, `clang/lib/AST`, `clang/lib/CodeGen` and
`clang/lib/Sema`), spelled as `${EPIC_CLANG_DIR}/Source/...`. The
Instrumentation list additionally needs a `PARTIAL_SOURCES_INTENDED` directive,
because that directory enforces source-file coverage. Headers are found via the
`${EPIC_CLANG_DIR}/Source` include directory added by
`CMake/InjectIncludeDirectories.cmake`, so both the in-tree hooks and the
out-of-tree sources include them with paths like
`"llvm/<Feature>/<Header>.h"`, with no redirect header or per-feature include
directory required.

compiler-rt is a separate CMake build, which `build.go` also gives
`EPIC_CLANG_DIR`. The patched `compiler-rt/lib/fuzzer/CMakeLists.txt` lists the
libFuzzer sources the same way, and puts its own directory on the include path,
because those sources include libFuzzer's internal headers by name.

`build.go` bidirectionally syncs between the local LLVM source commits and these
patch files, so a feature can be developed either by editing the patched source
tree directly or by editing the patch files (see
[Working on LLVM Source Changes](#working-on-llvm-source-changes)).

---

## libFuzzer Coverage Records

Before it fuzzes, libFuzzer runs every input of its seed corpus to learn what
each one covers, and keeps those that add coverage. For a slow target with a
large corpus, that can take most of a session. The `-coverage_records=<file>`
flag names a file of coverage records for the binary. While the seed corpus
loads, an input whose content has a record takes its features and PCs from the
record instead of running, and every other input runs as usual. The inputs are
taken in the same order. In fork mode, the parent does the same before the merge
with which it loads the seed corpus. It keeps a recorded seed that adds
features, merges only the seeds without a record, and doesn't pass the flag to
its jobs, which run only a few seeds each. Because the parent takes every
recorded seed before it merges the others, rather than all of them smallest
first, a large recorded seed can claim features that a smaller seed without a
record would have claimed. The parent can then keep more or fewer seeds than a
merge of every seed would, though they cover the same features.

The file is text. Its first line is
`libfuzzer-coverage-records 1 value_profile=<0|1>`, where `1` is the format
version and `value_profile` says whether the records were made with
`-use_value_profile=1`. Each other line is one record, with the SHA-1 of an
input's content in hex, its features and its PCs, separated by tabs. Features
and PCs are decimal numbers separated by spaces, as a merge writes them on its
control file's `FT` and `COV` lines. Every line, the last included, ends with a
line feed. A run without value profile drops the value profile features of
records made with it. libFuzzer numbers the stack depth features, which the
driver gives Linux targets, after the value profile features and only when value
profile is on, so a run moves a record's stack depth features to where it
numbers them.

A record need only hold what its input covers that inputs recorded before it
don't, as a merge's control file does. That works only when those inputs are in
the seed corpus too, so records suit a whole corpus rather than a sample of it.
The corpus then ends up with the coverage it has when every input runs, though
it can keep different inputs. A seed that takes its coverage from a record also
skips what only running it does. Leak detection and `-exit_on_*` don't see it,
entropic scheduling counts only the features its record holds, and it's kept
even if the target rejects it by returning `-1`, because a merge doesn't check
that. It doesn't count as a run, so `#N INITED`, `-runs` and the executed units
statistic leave it out, and its execution time is zero, which
`-entropic_scale_per_exec_time` favours.

libFuzzer ignores the whole file, with a warning that says why, when it can't be
read, when a line is malformed, when the last line has no line feed, as in a
file cut short, when two records have the same key, when a record names a
feature or a PC outside the binary's range, or when the records were made
without value profile and the run uses it. It also ignores a file with more than
10 million records, a record with more than 4 million features and PCs, or more
than 64 million in all, so that the records stay well below libFuzzer's memory
limit rather than ending the run as out of memory. Nothing else ties the
records to a binary, so the caller has to give a binary the records made for it.
libFuzzer also ignores the flag, with a warning, for a binary without a PC table
and with `-use_counters=0`, `-focus_function`, `-data_flow_trace`,
`-features_dir`, `-mutation_graph_file`, `-exit_on_src_pos` and `-exit_on_item`,
which need every input to run. In fork mode with `-keep_seed`, the parent keeps
every seed without merging, so it doesn't read the records. The flag does
nothing in the modes that don't load a seed corpus, such as `-merge`,
`-minimize_crash`, `-cleanse_crash` and running single inputs, and with
`-fork_corpus_groups=1` the parent's later merges run the whole corpus again.
libFuzzer logs how many records it loaded and how many seed inputs took their
coverage from them.

Because a record holds only what its input added to the inputs recorded before
it, an input that has since left the corpus can take features with it. A
feature that only such an input's record held is then missing from the loaded
corpus, so fuzzing reports it as new when a mutation finds it again.

The hooks live in `0014-Add-coverage_records-flag-to-libFuzzer.patch`,
which calls into `Source/compiler-rt/fuzzer/CoverageRecords.cpp` from
`Fuzzer::ReadAndExecuteSeedCorpora` and `FuzzWithFork`. The tests are under
`Lit/LibFuzzer/`, and build and run a Windows x64 fuzz target. Windows targets
have no stack depth features, so the tests write them into records by hand,
which checks that they're kept but not where a run numbers them. UnrealBuildTool
links a Linux libFuzzer executable built with the AutoRTFM compiler against the
libFuzzer runtime in `Engine/Binaries/Linux/EpicClang/<version>/lib/<triple>`,
rather than the one in the Linux toolchain's resource directory, so that it gets
this flag, and warns when that runtime is missing.

---

## Known Mangling and Demangling Bugs

AutoRTFM coverage indexing names each coverage flag by demangling its symbol
with `llvm-cxxfilt` on ELF and `llvm-undname` on PDB, and a name that the
demangler cannot decode keeps its mangled form in the coverage index (see
[Closed-Function Coverage](AutoRTFM.md#closed-function-coverage)).
`0011-Demangler-fixes.patch` fixes the demangler bugs that were found first.
The bugs below remain in EpicClang 23.1.5. They were found among the names that
a Linux `FortniteServerVM` coverage build could not demangle, and each has been
reproduced with a minimal source file.

The bugs in Clang's manglers produce names that no demangler can decode, or
that differ from what MSVC produces. Fixing one changes mangled names, which is
an ABI change, so upstream Clang makes such fixes selectable with
`-fclang-abi-compat`. The bugs in LLVM's demangler affect only the tools, and
can be fixed in a patch without changing any compiled code.

GNU `c++filt` 2.46 cannot decode any name that holds a type constraint (`Tk`)
or a vendor extended type with template arguments (`u<name>I...E`), so it
cannot serve as a reference for these names.

### Clang's Itanium Mangler

- A type constraint that names the current instantiation, such as `C<S>` or
  `C<S<T>>` inside the class template `S`, adds two substitution candidates
  where the ABI has one, because `mangleType(InjectedClassNameType)` mangles
  the specialization, which adds a candidate, and then adds another for the
  injected class name. Every later back-reference is one too high, so no
  demangler decodes the name. Clang mangles `template <C3<B1, B1> F> static
  void m(F, G*, G*)` in `B1<int>` as `_ZN2B1IiE1mITk2C3IS_IT_ES5_EiEEvS3_P1GS7_`,
  where the ABI's count gives `...S4_EiEEvS3_P1GS6_`. This accounts for most of
  the names that `FortniteServerVM` cannot demangle, among them every
  constructor of `TFunctionRefBase`, which is constrained on
  `CNotCVRefTo<TFunctionRefBase>`.
- A function parameter whose type is the function's own template parameter is
  written as a back-reference to a `T_` in the preceding type constraint, which
  names the class's template parameter instead. `template <C<T> U> void c(U)`
  in `S<int>` becomes `_ZN1SIiE1cITk1CIT_EiEEvS3_`, which `llvm-cxxfilt` prints
  as `void S<int>::c<int>(T)`. A constraint that names no template parameter,
  such as `C<int>`, is mangled correctly. The ABI has not settled how
  substitutions work inside a constraint
  ([cxx-abi #106](https://github.com/itanium-cxx-abi/cxx-abi/issues/106)), and
  [LLVM #89914](https://github.com/llvm/llvm-project/issues/89914) reports this
  shape of name.
- A constrained friend function template of a class template, declared at
  global scope, loses its enclosing class, so `operator==` in `X<U>` is mangled
  as `_ZFeqI1U...` where `_ZN1XI1UEFeq...` is expected. Inside a namespace it is
  mangled correctly, and a constrained friend that is not a template is mangled
  correctly at global scope too.
- The vendor builtin `__decay`, which libc++'s `std::decay_t` uses, is mangled
  as a nested-name prefix, as in `_Z2f3I1AEvT_Nu7__decayIS1_E1XE` for
  `typename std::decay_t<T>::X`, which the ABI's grammar does not allow. A
  `__decay` type that is not a prefix is mangled as a vendor extended type,
  which `llvm-cxxfilt` decodes.
- A pack that is substituted into a template parameter list leaves the
  placeholder `_SUBSTPACK_` in the name, as in
  `_ZN5tupleIJRdRbEE1fIJilEEEvDpPFv_SUBSTPACK_T_E`. This is a known gap in
  Clang ([LLVM #26427](https://github.com/llvm/llvm-project/issues/26427)), and
  the ABI has no mangling for it yet
  ([cxx-abi #111](https://github.com/itanium-cxx-abi/cxx-abi/issues/111)).
- A pack parameter of an alias template leaks into the type of a non-type
  template parameter as `sZT1_`, where `T1_` refers to no parameter of the
  function. libc++'s `__wrap_iter` constructors and `optional::operator=` are
  affected, through `_OrImpl<true>::_Result`.
- The type in an inheriting constructor's name (`CI2 <type>`) is not counted as
  a substitution candidate, so later back-references are one too low
  ([LLVM #239275](https://github.com/llvm/llvm-project/issues/239275)).

### Clang's MSVC Mangler

- The member names inside a class-type non-type template argument (the `$6`,
  `$7` and `$8` forms, and member pointers) are remembered for back-references,
  which MSVC does not do. Clang therefore mangles a name that refers to such an
  argument twice differently from MSVC, and neither `llvm-undname` nor MSVC's
  `undname` decodes Clang's form. For `f2<&g.i.v, &g.i.v>` Clang gives
  `??$f2@$MPEAH661?g@@3UOut@@Ai@@v@@$MPEAH661?1@3U2@A3@4@@@YAXXZ` and MSVC
  gives `...$MPEAH661?1@3U2@Ai@@v@@@@YAXXZ`.

### LLVM's Itanium Demangler

- The closure type of a generic lambda, written as a nested name inside
  template arguments, cannot be parsed, because the lambda's `T_` is resolved
  against the template argument list being parsed. `_Z4TakeIN1S1AMUlRT_E_EEvv`
  fails for a lambda in a member initializer, and lambdas in the initializers
  of inline variables fail the same way. Clang mangles these names as GCC does.
  Once such a name parses, its parameter is printed as `auto` where it is a
  substitution, which is the open question of
  [cxx-abi #106](https://github.com/itanium-cxx-abi/cxx-abi/issues/106).
- The target type of a conversion operator template can never take template
  arguments of its own, so a name such as `cvS0_IJT_T0_EEIS1_S4_E`, where the
  first argument list belongs to the target type and the second to the
  operator, cannot be parsed. GNU `c++filt` settles the ambiguity by giving the
  arguments to the type only when another argument list follows. The same
  limitation applies inside the parameter types of a conversion to a function
  pointer, and in cast expressions
  ([LLVM #238566](https://github.com/llvm/llvm-project/pull/238566)).

---

## Building the Compiler

Build the toolchain by running the `build.bat` (Windows) or `build.sh`
(macOS) wrapper from any directory. It drives the Go build tool that
fetches and patches LLVM, builds the compiler for each host, and deploys the
result.

### Prerequisites

These are the prerequisites on a Windows x64 machine. A Mac needs fewer, which
[Building on a Mac](#building-on-a-mac) lists.

- **Go compiler** -- download from https://go.dev/doc/install
- **`UE_SDKS_ROOT`** environment variable -- must point to the UE SDK root directory
- **Perforce (`p4`)** -- required for deployment steps
- **Git** -- required for fetching LLVM source
- **A Windows prompt** with the Visual Studio environment set up. Sysroot
  extraction requires a local NTFS volume supporting per-directory case
  sensitivity (Windows 10 1803 or newer). The script grants the current user
  delete-child access on the destination directories it creates before marking
  them case sensitive; this works without elevation when the user owns them.
- **A sysroot** for the generation being built, under `$UE_SDKS_ROOT/Sysroots/Linux`
  by default (see [Sysroots](#sysroots))
- **NSIS** (optional) -- needed only to produce the Windows installer from the
  `bundle` action. It is looked for in `C:/Program Files (x86)/NSIS/Bin` unless
  `NSIS_BIN` names another directory, and the installer is skipped without it.

The script automatically locates other tools (CMake, Ninja, Python) from the UE
engine tree.

### Basic Usage

```
build.bat                 # or ./build.sh
```

With no arguments the wrapper runs the default actions: **build**, **test**, and
**deploy**. The examples below use `build.bat`; `./build.sh` is the macOS
equivalent.

### Actions

Actions are positional arguments that control which phases to run. If no actions are
specified, the defaults (build, test, deploy) are used. Specify one or more to run
only those phases.

| Action | Default | Description |
|--------|---------|-------------|
| `clean` | no | Deletes build/install/test directories before building |
| `genpgo` | no | Builds a PGO-instrumented compiler, compiles the profiling targets with it, and merges the resulting profraw files into profdata |
| `build` | yes | Builds compiler-rt for every target and each host toolchain in `hostsToBuild` that this machine builds (see [Overview](#overview)) |
| `test` | yes | Runs the lit test suite four times, with and without `-autortfm-verify`, in each AutoRTFM instrumentation mode. Naming tests after this action runs only those. See [Running Specific Tests](#running-specific-tests). Does nothing on a Mac |
| `bundle` | no | Assembles the distributable Linux toolchain from a previous build. See [Bundles](#bundles) |
| `deploy` | yes | Copies built binaries to the deployment directories and p4 reconciles them into the default changelist |

Examples:
```bash
# Full rebuild from clean
build.bat clean build test deploy

# Build only, no tests or deployment
build.bat build

# Run tests only (assumes a previous build exists)
build.bat test

# Run one test only
build.bat test AutoRTFM/Linkage/ICFFoldSafety.cpp

# Deploy only (copies previously built artifacts)
build.bat deploy

# Full rebuild, then assemble the distributable Linux toolchain
build.bat clean build test bundle

# Generate PGO profile data
build.bat genpgo
```

### Running Specific Tests

Arguments that follow the `test` action, up to the next action, name the tests
to run instead of the whole suite. This is the best way to run a single test.
The script knows which `llvm-lit.py` to run, which built compiler to put on its
path, and which `--param` values `lit.cfg` needs for the sysroots and the
Windows system include paths. It also maps the virtual drive that the build
directory sits on. A lit command line written by hand has to get all of that
right.

Each argument is a file glob, relative to the `Lit` directory, matching a test
file or a directory of tests. A wildcard matches inside one path component,
just as it does in a shell, so a pattern needs as many directories as the path
to the test.

```bash
# Run one test
build.bat test AutoRTFM/Linkage/ICFFoldSafety.cpp

# Run one directory of tests
build.bat test AutoRTFM/Linkage

# Run one test without naming its directory
build.bat test AutoRTFM/*/ICFFoldSafety.cpp

# Run a directory and a single test from elsewhere in the tree
build.bat test AutoRTFM/Linkage EpicTSAN/AutoRTFMInternal.cpp

# Rebuild the compiler first, then run one test against it
build.bat build test AutoRTFM/Linkage/ICFFoldSafety.cpp
```

A pattern that matches nothing is an error, so a mistyped path fails instead of
quietly running fewer tests than were asked for. The `Inputs` directories never
match, because they hold input files for the tests next to them rather than
tests. Overlapping patterns are fine, and each test still runs once in each
configuration. The named tests run four times, just as they do in a full run.

### Flags

| Flag | Default | Description |
|------|---------|-------------|
| `--verbose` | `false` | Print verbose messages (full build output instead of progress bar) |
| `--build` | `RELEASE` | CMake build type (`RELEASE`, `DEBUG`, etc.) |
| `--version` | `all` | Comma-separated list of LLVM versions to build (e.g., `23`, `llvm-23`). Default builds all versions. |
| `--force-deploy` | `false` | Deploy even if the build type is not RELEASE |
| `--skip-p4-reconcile` | `false` | Skip the p4 reconcile and file-type steps in deploy. Use this when a later step, such as the BuildGraph `<Reconcile>` task, owns p4 submission |
| `--uba` | `false` | Distribute the ninja build and install step via `UbaNinja.exe` |

Examples:
```bash
# Debug build
build.bat --build DEBUG build

# Build all versions with verbose output
build.bat --verbose build

# Build and test a specific LLVM version without deploying
build.bat --version 23 build test

# Build and test all versions without deploying
build.bat build test
```

### What the Build Does

On a Windows x64 machine the build script performs these steps in order.
[Building on a Mac](#building-on-a-mac) covers how a Mac differs.

1. **Sync LLVM source** -- Fetches LLVM from `github.com/llvm/llvm-project.git` at
   the tag pinned for the version in `allLLVMVersions` (for example
   `llvmorg-23.1.5`). The source is checked out to
   `Engine/Intermediate/EpicClang/llvm-<N>/source/`. The
   script then applies the series of git format-patch files from
   `Engine/Source/Programs/EpicClang/Patches/LLVM<N>/` on top of the tag, one file
   per feature. See [Out-of-Tree Sources and LLVM
   Patches](#out-of-tree-sources-and-llvm-patches) for the current series. The
   script bidirectionally syncs between the local source
   commits and the P4 patch files (source changes export new patches; patch file
   changes re-apply to the source), tracking each patch's content by SHA256 hash
   in a `source-patch-cache.json` file in the intermediate directory.

2. **Sync rpmalloc** -- Fetches rpmalloc 1.4.5 from GitHub. Used as
   `LLVM_INTEGRATED_CRT_ALLOC` for improved Windows build performance (release
   builds only).

3. **Resolve the sysroot** -- Locates the sysroot generation named by the
   version's `sysrootTag` in the sysroot store and extracts its HostWin64 tree
   into `Engine/Intermediate/EpicClang/sysroots/<tag>/`. Extraction is skipped
   while the archive is unchanged. A missing sysroot fails here, before any
   compiling. See [Sysroots](#sysroots).

4. **Build compiler-rt** -- Builds runtime libraries for four target
   architectures, including the libFuzzer, XRay and ORC runtimes:
   - `x86_64-pc-windows-msvc`
   - `aarch64-pc-windows-msvc`
   - `x86_64-unknown-linux-gnu`
   - `aarch64-unknown-linux-gnueabi`

5. **Build libc++** -- Builds static libc++ and libc++abi for each Linux target
   against the sysroot. See [C++ Standard Library](#c-standard-library).

6. **Build Clang host toolchains** -- Builds Clang, LLD, and clang-tools-extra
   (for clangd) once per host in `hostsToBuild`. A host is the platform the
   compiler binaries run on: Windows x64, Windows arm64, Linux x64, and Linux
   arm64. The Windows x64 host is built natively with a bootstrap Clang from
   `$UE_SDKS_ROOT`; the other three are cross-built from that same x64 machine
   and reuse its native LLVM tools (tblgen, etc.) via `-DLLVM_NATIVE_TOOL_DIR`.
   A version's `bootstrapVersion` overrides the default bootstrap compiler
   when its libc++ needs a newer one.
   The Windows arm64 host uses the aarch64 import libraries and
   `CrossCompileForWindowsArm64Toolchain.cmake`. The Linux hosts are
   cross-built with the bootstrap Clang against the extracted sysroot through
   `CrossCompileForLinuxToolchain.cmake`, with the target triple and zlib
   flavor selected by host architecture. Key CMake settings common to all hosts:
   - LLVM projects: `clang;lld`, plus `clang-tools-extra` for clangd on
     everything but a PGO-instrumented build
   - Targets: `AArch64;X86`
   - `-DEPIC_CLANG_DIR=<path>` -- points to `Engine/Source/Programs/EpicClang/`; the
     patched `CMakeLists.txt` files spell out-of-tree source paths as
     `${EPIC_CLANG_DIR}/Source/...`
   - `-DCMAKE_PROJECT_LLVM_INCLUDE=.../InjectIncludeDirectories.cmake` -- injects
     include paths for the out-of-tree headers

   The Windows hosts additionally use the PGO profile data if available
   (`llvm<N>-instrumented.profdata`, generated once on x64 and reused by the
   arm64 host), static CRT linkage (`/MT`), and PDB generation for release
   builds. The native Windows x64 host also links the rpmalloc CRT allocator
   for build performance.

7. **Run tests** -- Executes the lit test suite in `Engine/Source/Programs/EpicClang/Lit/`
   four times, with and without `-autortfm-verify`, each in the default AutoRTFM
   instrumentation mode and in the early instrumentation mode
   (`-autortfm-early-instrumentation`).

   The suite covers every hosted feature, with one top-level directory each for
   AutoRTFM, EpicTSAN, the Unreal Engine diagnostics, libFuzzer and CodeView
   debug information. Tests run only for the native Windows x64 host. The
   cross-built hosts cannot execute on the build machine, and the macOS host is
   not tested (see [Building on a Mac](#building-on-a-mac)). Naming tests after
   the action runs only those, which is how to run a single test while working
   on it. See
   [Running Specific Tests](#running-specific-tests).

8. **Deploy** -- For versions with `deployToP4` enabled, copies the built
   binaries to the deployment directories, one root per host operating system:
   - Windows: `Engine/Binaries/Win64/EpicClang/<version>/`
   - Linux: `Engine/Binaries/Linux/EpicClang/<version>/`
   - macOS: `Engine/Binaries/Mac/EpicClang/<version>/`

   Beneath each root the layout is keyed by architecture. Each host's compiler
   binaries live under `bin/<hostArch>` (`bin/x64`, `bin/arm64`), the shared
   clang resource headers under `include`, and the per-target compiler-rt
   runtimes under `lib/<targetArch>`. Linux roots also retain `lib/<triple>`
   for the clang driver's resource-directory lookup. The macOS root keeps its
   runtimes in `lib/darwin` instead, because each Darwin runtime is one library
   for every architecture and that is where the driver looks for them. System
   sanitizer ignorelists live under `share` in every root, and the Windows and
   Linux roots also keep the DFSan ABI list there. The per-host binaries are
   the ones listed in [Overview](#overview).

   Deploy clears the roots of the hosts this machine builds and recopies every
   deployed version, so the `deploy` action is an error unless `--version`
   selects all of them. It leaves the other machine's root alone.

For Windows AutoRTFM targets, UnrealBuildTool ranks in-tree EpicClang versions
by `PreferredClangVersions` in `Engine/Config/Windows/Windows_SDK.json`.

For Linux AutoRTFM targets, UnrealBuildTool uses the deployed EpicClang whose
major matches the Linux SDK's clang (currently LLVM 23), with the SDK's sysroot,
resource directory, compiler-rt and libc++. Changing the SDK version in
`Engine/Config/Linux/Linux_SDK.json` therefore also changes the EpicClang
version.

Every Windows image the build links carries a hash of its own contents in the
COFF `TimeDateStamp` field, rather than the wall-clock time, which is what
`lld-link` writes there under `/Brepro`. Microsoft Symbol Server keys an image by
its file name, that stamp and its `SizeOfImage`, so hashing the contents keeps
the build reproducible while still giving every distinct image a key of its own.
It also makes the stamp a canary for reproducibility, because two builds of the
same sources can disagree on it only if they disagree on the bytes.
`windowsLinkerFlags` in `build.go` covers the details.

### Building on a Mac

Run `./build.sh` on an arm64 Mac to build the macOS arm64 and x64 hosts and the
Darwin runtimes. A Mac needs Go, Git, Perforce, Xcode, and ninja on `PATH`, because the
engine tree's ninja is Windows only. It does not need `UE_SDKS_ROOT`, a
bootstrap compiler or a sysroot. CMake and Python come from the engine tree, as
they do on Windows.

The build differs from the Windows one in these ways.

- The macOS hosts are built by Xcode's compiler against the macOS SDK, for the
  oldest macOS that the editor supports. They link only libraries that ship
  with macOS. The arm64 host is built natively, and the x64 host is
  cross-compiled with the arm64 build's LLVM build tools.
- The Darwin runtimes are built after the hosts, by the arm64 host compiler
  just built. Each runtime is one library with an arm64 and an x86_64 slice,
  which serves both hosts.
- There is no subst drive. The build uses the real project root, and the
  prefix maps keep it out of compiled output.
- PGO and rpmalloc are Windows only, and there is no sysroot or libc++ to
  build, because Darwin targets use the libc++ in the macOS SDK.
- The `test` action does nothing. The lit suite compiles for Windows and Linux
  targets, against the Windows SDK headers and the Linux sysroots, which only
  the Windows machine has.
- Deploy writes only the macOS root, and the arm64 binaries keep the ad-hoc
  signature that Xcode's linker gives every arm64 binary.

### Building on Horde

The `EpicClang` BuildGraph class builds every host on the farm. A Windows
agent builds, tests and deploys the Windows and Linux hosts and signs the
Windows binaries, and a Mac agent builds, deploys and signs the macOS hosts.
The Windows agent's Submit node receives the signed macOS binaries from the
Mac agent and reconciles all three deploy roots into one changelist. The
submit step runs only with `-DeliverBinariesOnSuccess=true`.

After signing, the Windows agent builds AutoRTFMTests and AutoRTFMEngineTests
for Win64 with the deployed toolchain and runs them, and Submit waits for them
to pass. `-AutoRTFMTestTargets=` replaces that list with other targets,
separated by semicolons, which build with `-Compiler=EpicClang`. Submit needs
at least one. The step fails if the agent's AutoSDK has a Win64 EpicClang,
because UnrealBuildTool would build with that one instead.

Every node after Build uses the build tree and deploy roots that the earlier
nodes left in the agent's workspace. Horde runs a retried node in a fresh
workspace, so a node after Build fails if it isn't running alongside the Build
that it follows. Run the whole job again instead of retrying such a node.

The Windows agent's AutoSDK doesn't carry the sysroot store, so its Acquire
node copies the HostWin64 archive of each generation from the depot into
`Engine/Intermediate/EpicClang/sysroot-store/Linux` and points
`UE_SYSROOTS_ROOT` there.

#### Landing a compiler change

A compiler or runtime change lands together with the binaries built from it,
in one changelist. Developers don't check in binaries themselves.

1. Build and test the change locally, then shelve it. The job ignores any
   shelved files under the deploy roots in `Engine/Binaries/*/EpicClang`,
   because the changelist takes the binaries that the job builds.
2. Get the shelf reviewed in Swarm.
3. Run the **Build and Submit EpicClang** template against the shelf, with
   **Submit on success** ticked. Leave Horde's own option to submit the shelf
   unticked, because the job submits the shelf itself. Untick **Submit on
   success** for a dry run that only builds and tests the shelf.

When every node passes, Submit unshelves the shelf into a new changelist and
adds the signed binaries for every host. The build account submits that
changelist and owns it. It takes the shelf's description as it was when the job
started, so finish editing the description first, and it adds a `#preflight`
tag. If the description has no `#review-N` tag, Submit asks Swarm for the
review that holds the shelf and adds its tag, which links the changelist to the
review. If that lookup fails, for example because the shelf has no review or is
in more than one, or because Swarm can't be reached or rejects the build
account, the job warns and lands the changelist without the tag. Submit also adds
`public` to the description's `#okforgithub` tag, which engine changes in this
stream need. If the description names anything that the server asks further
`#okforgithub` values for, add them to the shelf's description before running
the job, because the submit fails without them.

The changelist holds exactly the source that the job built and tested, so the
job fails without submitting anything in these cases:

- The shelf contains files outside the stream, moves files in a deploy root,
  or holds nothing outside the deploy roots.
- The shelf changed after the job started. Each agent's first node checks that
  its workspace holds the shelf's current content and records the shelf, and
  Submit compares the shelf with those records.
- A shelved file has a newer depot revision than the one the shelf is based
  on. Sync, resolve and reshelve, then run the preflight again.

The shelf's own pending changelist stays behind, so revert and delete it once
the job has submitted. A change that other streams also need has to be landed
in each of them the same way, because merging a compiler change doesn't rebuild
its binaries.

### Directory Layout

```
$UE_SDKS_ROOT/Sysroots/Linux/<tag>/  # Sysroot store, one directory per generation
  sysroot-<tag>-HostWin64.zip         #   (UE_SYSROOTS_ROOT overrides the root)
  sysroot-<tag>-HostLinux.zip

Engine/Intermediate/EpicClang/
  llvm-repo/                          # Clean LLVM git checkout (fetch-only)
  rpmalloc/                           # rpmalloc source
  sysroots/<tag>/HostWin64/           # Sysroot extracted for compiling
  sysroot-store/Linux/<tag>/          # Horde Windows agent's copy of the sysroot store
  llvm-<N>/                           # Separate trees for each supported version
    source/                           # LLVM source with patches applied
    compiler-rt-release-<tag>/
      build/<triple>/                 # compiler-rt build artifacts, per target triple
      install/<triple>/               # compiler-rt install, per target triple
    libcxx-release-<tag>/
      build/<triple>/                 # libc++ build, per Linux target triple
      install/<triple>/               # libc++ install, per Linux target triple
    clang-release-<tag>/
      build/<host>/                   # Clang build, per host flavor (e.g. windows-x64,
                                      #   windows-arm64, linux-x64, linux-arm64)
      install/<host>/                 # Clang install, per host flavor
      test/windows-x64/               # Test output (native host only)
    bundle/
      Host{Win64,Linux}/<version>/    # Staged bundle trees
      out/                            # Finished installer, zip and tar.gz

Engine/Source/Programs/EpicClang/
  go.mod                              # Go module (epicgames.com/epicclang)
  build.bat  build.sh                 # Convenience wrappers around Scripts/cmd/build
  symbolize.bat  symbolize.sh         # Convenience wrappers around Scripts/cmd/symbolize
  Scripts/
    cmd/
      build/                          # The toolchain build tool (build.bat / build.sh)
      symbolize/                      # The crash symbolizer (symbolize.bat / symbolize.sh)
    utils/
      uepaths/                        # Project root + intermediate directory layout
      fs/                             # Filesystem helpers
      term/                           # Terminal colour handling
  CMake/                              # CMake toolchain and include-injection files
  Docs/                               # Compiler design docs and the style guide
  Lit/                                # Lit test suite, one directory per feature
  Patches/LLVM<N>/                    # Feature patches for each supported version
  ProfData/
    llvm<N>-instrumented.profdata     # PGO profile data where configured
  Source/
    clang/AutoRTFM/                   # Out-of-tree Clang sources (AutoRTFM)
    clang/Diagnostics/                # Out-of-tree Clang sources (UE diagnostics)
    llvm/AutoRTFM/                    # Out-of-tree LLVM sources (AutoRTFM)
    llvm/EpicTSAN/                    # Out-of-tree LLVM sources (EpicTSAN)
    compiler-rt/fuzzer/               # Out-of-tree libFuzzer sources (coverage records)

Engine/Binaries/Win64/EpicClang/<version>/   # Windows deployment
  Build.version                              #   semantic version and build id
  bin/x64/                                   #   Windows x64 host compiler binaries
  bin/arm64/                                 #   Windows arm64 host compiler binaries
  include/                                   #   shared clang resource headers
  share/                                     #   system sanitizer ignorelists and DFSan ABI list
  lib/x64/  lib/arm64/                       #   per-target compiler-rt runtimes
Engine/Binaries/Linux/EpicClang/<version>/   # Linux deployment
  Build.version                              #   semantic version and build id
  bin/x64/  bin/arm64/                       #   Linux host compiler binaries
  include/                                   #   shared clang resource headers
  lib/x64/  lib/arm64/                       #   per-target compiler-rt runtimes
  lib/x86_64-unknown-linux-gnu/              #   identical runtimes in clang driver layout
  lib/aarch64-unknown-linux-gnueabi/         #   identical runtimes in clang driver layout
  share/                                     #   system sanitizer ignorelists and DFSan ABI list
Engine/Binaries/Mac/EpicClang/<version>/     # macOS deployment
  Build.version                              #   semantic version and build id
  bin/x64/  bin/arm64/                       #   macOS host compiler binaries
  include/                                   #   shared clang resource headers
  lib/darwin/                                #   Darwin compiler-rt runtimes (arm64 and x86_64)
  share/                                     #   system sanitizer ignorelists
```

### PGO (Profile-Guided Optimization)

The build supports PGO to optimize the compiler itself:

1. Run `build.bat --version <N> genpgo` to:
   - Build a PGO-instrumented version of Clang.
   - Temporarily deploy the Windows x64 compiler and resources with a
     `Build.version` file for UBT's version and build-id validation, plus
     Linux compiler-rt runtimes for cross-compilation.
   - Compile the profiling targets to collect profiles.
   - Merge the `.profraw` files into `ProfData/llvm<N>-instrumented.profdata`
     using the version's bootstrap `llvm-profdata`.
2. Subsequent `build` runs automatically use the profdata for both Windows
   hosts if it exists. The Linux hosts build without compiler PGO.

Versions without a `profdata` entry in `allLLVMVersions` build without PGO,
and `genpgo` skips them.

Profile generation temporarily swaps both deployment roots and uses deferred
restoration on success or failure. Do not run another compiler
build, deployment or UBT workload concurrently. The profiling targets run with
`-NoUBA -NoVFS -NoRadObj`, since native execution cannot resolve UBA virtual
paths or produce RadObj files. `-NoVFS` and `-NoRadObj` are passed inside each
target argument list. The raw profiles are removed after the merge or a failed
action. Allow ample free space before starting; profiling can produce hundreds
of GiB of raw profiles.

### Working on LLVM Source Changes

The build script bidirectionally syncs between the local LLVM source tree
(`Engine/Intermediate/EpicClang/llvm-<N>/source/`) and the patch files in
`Engine/Source/Programs/EpicClang/Patches/LLVM<N>/`. Each patch file is one commit
on top of the upstream LLVM tag, and each carries the hooks for a single feature,
so extending a feature means amending its commit rather than adding another one.

- **Edit LLVM source directly** in the `source/` directory and commit with a
  descriptive message. On the next build, the script detects the new commit and
  exports it as a new numbered patch file to the P4 patch directory.
- **Edit a patch file** (e.g., from a p4 sync). On the next build, the script
  detects the change, resets the source to the tag, and re-applies all patches.
- If **both** a source commit and its corresponding patch file have changed, the
  script errors and requires manual resolution.
- To **extend an existing feature**, amend that feature's commit with
  `git rebase -i <tag>` in the source checkout, then run `build.bat`, which
  updates the feature's patch file in place.
- To **add a feature**, make the changes in the source checkout and commit them
  with a descriptive message, which becomes the patch subject, then run
  `build.bat`, which exports the new commit as a numbered patch file and
  reconciles it.

### Adding an LLVM Version

Add an `allLLVMVersions` entry with its pinned release, patch directory and
sysroot generation. Leave `profdata` empty and `deployToP4` false until profiling
and deployment are ready. Override `bootstrapVersion` only when the new libc++
requires a newer host compiler; keep existing versions' bootstrap unchanged.

Create the new version's intermediate checkout at the previous upstream tag,
copy the previous version's patches into it as feature commits, then rebase
those commits onto the new tag. Resolve hook conflicts and drop patches whose
behavior is already upstream. Keep the new P4 patch directory empty for the
first sync so `build.go` exports the rebased commits rather than resetting them.
Run `build.bat --version <N> build test` and check the exported patches are
opened for add and apply cleanly to the new tag. Subsequent syncs should be
no-ops.

Keep `Source/`, `CMake/` and `Lit/` shared. Prefer code and checks valid for all
versions; use version guards only where their APIs or output genuinely differ.
Amend the relevant feature commit for any in-tree hook fix and let the script
re-export it. Complete `build test` for every supported version, including both
verifier modes, after the final shared change.

When switching the engine to a new LLVM release, update
`PreferredClangVersions` in `Engine/Config/Windows/Windows_SDK.json` and the
Windows LLVM `SdkInfo` entry in `Engine/Programs/UnrealGameSync/UnrealGameSync.ini`
as part of deployment. For the Linux version settings, see
[Distribution through AutoSDK](#distribution-through-autosdk).

---

## Linux Toolchain

The toolchain UE builds Linux targets with is two independently versioned
artifacts. A sysroot, tagged by distro, supplies the C library, the kernel
headers and the GNU cross tools. The compiler, tagged by LLVM version, is
EpicClang. The `bundle` action joins them into the toolchain named
`<revision>_clang-<llvm>-<tag>`, for example `v27_clang-23.1.5-rockylinux8`.

### Sysroots

`Engine/Build/BatchFiles/Linux/Toolchain/RunMe.sh` produces the sysroots, building
them with crosstool-ng in a Docker container. A sysroot changes only when the
minimum supported distro does, so it is rebuilt rarely and lives outside any UE
stream, in a store under `$UE_SDKS_ROOT/Sysroots/Linux` that `UE_SYSROOTS_ROOT`
can override.

Each generation holds one archive per host, because the GNU cross tools in
`bin/` are host-specific. They stay archives because the sysroot contains
headers whose names differ only in case, which neither a case-insensitive
Perforce server nor an unpacked tree on Windows can hold. The build extracts the
HostWin64 archive into the intermediate directory to compile against, and
bundling stages straight from the archives.

### C++ Standard Library

The sysroot does not carry libc++. The build compiles static libc++ and
libc++abi for each Linux target against the sysroot, without LLVM's unwinder,
and installs them under `libcxx-release-<tag>/install/<triple>`. The lit suite
takes its C++ headers from there through the `LIBCXX_X64_DIR` and
`LIBCXX_AARCH64_DIR` parameters, and bundling stages them into each target tree.

### Bundles

`build.bat bundle` assembles the distributable toolchain from a previous build
and writes three archives to `Engine/Intermediate/EpicClang/llvm-<N>/bundle/out/`.

| Archive | Use |
|---------|-----|
| `<version>.exe` | Installer for Windows hosts. Requires NSIS. |
| `<version>-windows.zip` | The same Windows-hosted toolchain as a plain archive |
| `native-linux-<version>.tar.gz` | Toolchain for Linux hosts |

Each holds a directory per target triple, combining the sysroot, the Clang tools
Unix.cmake resolves by name, the clang resource directory with its compiler-rt
runtimes, and libc++. The root also carries the sysroot's `build/` provenance and
a `ToolchainVersion.txt`. This is the layout Unix.cmake, LinuxToolChain.cs and
SetupToolchain.sh read.

Bundles are produced for the x64 hosts. On Windows, staging marks the directories
holding case-colliding headers as case sensitive before writing into them, which
requires delete-child access on those directories. The shared directory helper
grants that right to their owner before setting the flag. Sysroot extraction
with this helper is verified unelevated; full bundle staging is not. The
installer script refuses to compile without
`TOOLCHAIN_VERSION`, so it is built only through `bundle`.

### Distribution through AutoSDK

CarefullyRedist carries the installer under HostWin64 and the tar.gz under
HostLinux, alongside the hooks in `Engine/Build/BatchFiles/Linux/Toolchain/AutoSDK/`.
`setup.bat` runs the installer silently into the version directory with `/NOENV`,
and `setup.sh` extracts the archive in place. Either way the toolchain lives at
`<autoSDKRoot>/<version>/<triple>/`, and `unsetup.bat` and `unsetup.sh` remove
what the matching setup hook installed.

`/NOENV` marks an install that AutoSDK manages, so the installer claims nothing
machine-wide: no Add/Remove Programs entry and no `LINUX_MULTIARCH_ROOT`.
AutoSDK supplies the environment per build through `OutputEnvVars.txt` and
removes the toolchain through `unsetup.bat`, which runs `uninstall.exe`
directly. A licensee installing by hand gets both, and uninstalling that way
clears `LINUX_MULTIARCH_ROOT` only when it still points at the install being
removed.

When changing the Linux toolchain version, update
`Engine/Config/Linux/Linux_SDK.json` and the Clang version gate in
`LinuxToolChain.cs` together. Update the Linux toolchain `SdkInfo` entry in
`Engine/Programs/UnrealGameSync/UnrealGameSync.ini` so UnrealGameSync points to
the matching installer.

### Adding a Sysroot Generation

A second `allLLVMVersions` entry differing only in `sysrootTag` builds the same
LLVM against another generation. The two share the source checkout and the patch
series, and the tag in each build tree's name keeps their artifacts apart.

---

## Command-Line Tools

The EpicClang module hosts more than one tool under `Scripts/cmd/`. Run each
through its wrapper at the module root (`build.bat`/`build.sh`,
`symbolize.bat`/`symbolize.sh`), which works from any directory and keeps your
working directory, so a tool like `symbolize` reads its file argument relative to
where you invoke it. The tools share code under `Scripts/utils/`.

| Tool | Package | Wrappers | Purpose |
|------|---------|----------|---------|
| build | `Scripts/cmd/build` | `build.bat`, `build.sh` | Build, test, and deploy the toolchain (see [Building the Compiler](#building-the-compiler)) |
| symbolize | `Scripts/cmd/symbolize` | `symbolize.bat`, `symbolize.sh` | Turn a crash backtrace into functions and source locations |

`rtfmcov`, which turns AutoRTFM coverage into the functions that ran in closed
context and which UnrealBuildTool runs to index a coverage-enabled link, is not
part of this toolchain. Its binaries are deployed to
`Engine/Restricted/NotForLicensees/Binaries`.

### Symbolizing Crashes

The compiler binaries deployed to P4 ship without debug symbols, so a crash in
`EpicClang-cl.exe` prints only raw module offsets:

```
0x00007FF7014EFFBD, ...\EpicClang-cl.exe(0x00007FF6FEC40000) + 0x28AFFBD byte(s)
```

Because the toolchain is built reproducibly, the binary in the intermediate
build tree is byte-identical to the deployed one, so the PDB the build leaves
behind describes the same addresses. The `symbolize` tool reads each frame's
module offset, adds the object file's preferred image base to recover the
virtual address, and resolves it with `llvm-symbolizer` against the intermediate
`clang.exe` and its `clang.pdb`.

Save the crash text to a file and run the wrapper. It works from any directory
and reads the crash file relative to where you run it:

```
symbolize.bat crash.txt          # or ./symbolize.sh crash.txt
```

The crash text can also be piped in on stdin. Lines that are not stack frames
are passed through unchanged, and system-DLL frames keep the crash reporter's
own symbol. Source locations are rewritten from the build's virtual drive back
to the real project root so they are clickable.

By default the tool detects the LLVM version and host flavor from the crashing
module's path and symbolizes against the release build under
`Engine/Intermediate/EpicClang/llvm-<version>/clang-release/build/<flavor>/bin`.
Override any of these with flags:

| Flag | Default | Description |
|------|---------|-------------|
| `--version` | detect | LLVM version to symbolize against |
| `--flavor` | detect | Build flavor, e.g. `windows-x64` |
| `--build-type` | `release` | cmake build type the intermediate tree was built with |
| `--obj` | derived | Object file to symbolize against (its PDB must sit beside it) |
| `--symbolizer` | found | Path to `llvm-symbolizer` |

The intermediate build must be the one that produced the crashing binary (the
same source revision). If the local build has changed since deploy, the resolved
locations will be wrong; the tool prints a warning when no frame resolves, which
usually means the build does not match. Symbolization is currently supported for
the Windows (PE/PDB) host builds only.

### Why go.mod and go.work

The whole EpicClang directory is a single Go module named
`epicgames.com/epicclang`, because Go lets one package import another by import
path only when both belong to a module, and the tools under `Scripts/cmd/` share
the packages under `Scripts/utils/`.

The module is what allows that split, but Go picks the active module from the
current working directory, so `go run ./Scripts/cmd/build` only resolves from
inside the module. Changing directory first would break the tools that take a
path argument, since `symbolize` reads its crash file relative to where the user
invoked it.

`go.work` solves both at once. Setting `GOWORK` to its absolute path makes the
module active regardless of the working directory, so a tool runs as
`go run epicgames.com/epicclang/Scripts/cmd/<tool>` from anywhere with its
relative path arguments intact. That is all the wrappers do. Each derives the
path to `go.work` from its own location, exports `GOWORK`, and runs its tool by
import path without changing directory. The EpicClang BuildGraph does the same,
writing `GOWORK` into the environment file its build nodes pass to Go.
