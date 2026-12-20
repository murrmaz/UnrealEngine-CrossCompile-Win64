# Testing VerseTestIncremental

The tests are the `.versetest` files of the mainline runner, in `Engine/Source/Programs/VerseTestScriptCmd/Tests`. The host runs them in five ways:

| Command | What runs | What it checks |
| --- | --- | --- |
| `test <path>` | The Legacy runner, through semantic analysis and IR generation | The Legacy copy still behaves as mainline does |
| `test -parse <path>` | The Legacy runner, ended before semantic analysis | The parser asserts alone |
| `testcompare <path>` | `test -parse`, then the same files through the queries | The queries agree with Legacy on every parser assert |
| `testcompare -sema <path>` | `test`, then the same files through the queries | The same, and how many `assert_semantic_error` asserts pass through the queries |
| `testcompare -idents <path>` | As `-sema`, and the identifier dump of each assert body on both sides | The same, and that every identifier the lookup resolves means what it means to Legacy |

The parser asserts are `assert_valid_syntax`, `assert_syntax_error` and `assert_roundtrip`. Nothing is executed by any of the three: the host has no VM.

## Build

From the workspace root:

```
Engine\Build\BatchFiles\Build.bat VerseTestIncremental Win64 Development -WaitMutex
```

Before a change is submitted, also build without unity files and with each header compiled alone, as the presubmit does:

```
Engine\Build\BatchFiles\Build.bat VerseTestIncremental Win64 Development -WaitMutex -DisableUnity -IncludeHeaders
```

## Run

The first argument is the project to open and `-run` takes the commands, separated by `;`. The tests compile against the packages of the `VerseTestScript` test project, so that is the project to open. Run from the workspace root:

```
Engine\Binaries\Win64\VerseTestIncremental.exe VerseTestScript -run="test Engine/Source/Programs/VerseTestScriptCmd/Tests"
Engine\Binaries\Win64\VerseTestIncremental.exe VerseTestScript -run="test -parse Engine/Source/Programs/VerseTestScriptCmd/Tests"
Engine\Binaries\Win64\VerseTestIncremental.exe VerseTestScript -run="testcompare Engine/Source/Programs/VerseTestScriptCmd/Tests"
Engine\Binaries\Win64\VerseTestIncremental.exe VerseTestScript -run="testcompare -sema Engine/Source/Programs/VerseTestScriptCmd/Tests"
Engine\Binaries\Win64\VerseTestIncremental.exe VerseTestScript -run="testcompare -idents Engine/Source/Programs/VerseTestScriptCmd/Tests"
```

- `<path>` is one `.versetest` file or a directory, searched recursively. A relative path is looked for under `TestProjects`, the workspace root and the launch directory.
- Without `-run` the host is interactive: `open VerseTestScript`, then the same commands. `help` lists them.
- The exit code is 0 if everything passed and 1 if not. Read the exit code of the host itself: a pipe hides it. A failed `check` prints `Assertion failed:` with its message and a callstack on stdout, and the exit code is 3.

## What a passing run looks like

On the 963 files, as of 2026-12-13:

- `test`: 0 errors, about 100 seconds. Asserts executed: 2159 `assert_valid`, 453 `assert_valid_syntax`, 337 `assert_syntax_error`, 4339 `assert_semantic_error`, 0 `assert_ir_error`, 383 `assert_roundtrip`. Every `assert_ir_error` is inside `bp_vm_only{}` or `verse_vm_todo{}`.
- `test -parse`: 0 errors. 453, 337 and 383 of the parser asserts; the other asserts are counted as not run.
- `testcompare`: about 36 seconds. It ends with these lines, the second and third the counters of the file system and of the queries:

  ```
  Queries: 1173 asserts from 963 files, 0 failed.
    File system: ..
    Queries: ..
  0 differences between Legacy and the queries.
  0 asserts where the queries report a glitch Legacy does not.
  0 asserts with an entry of the override file: phase 0 (0 pass), decided 0 (0 pass), order 0 (0 pass); 0 asserts need a new `order` entry; 0 errors of the override file.
  ```

`testcompare -results=<file> <path>` also writes what every assert did to `<file>`, as tab-separated lines:

- `F`, then the script's path. One per script, before its asserts.
- `A`, then the macro, row, column, the Legacy result, the query result, whether the two agree, and the reason of the assert's entry in the override file (`phase`, `decided`, `order`), `-` with none. A result is `1` passed, `0` failed or `-` not run on that side. Of an assert with a `phase` or `decided` entry the two agree if the queries pass it ("The override file" below).
- `I`, with `-idents`: the row, column and text of an identifier of an assert body, Legacy's resolution, the queries' resolution, and the outcome (`same`, `different`, `not handled`, `legacy only`, `queries only`).
- `E`, with `-idents`: the same fields for a place of an expression, whose text is `(<Vst element> <end row>:<end column>)` and whose Legacy resolution is the analyzed nodes at the place, with the steps between them.

`testcompare` fails if an assert fails on the query side or if the two sides differ. A difference is listed with the file, position and macro, then each side's result: passed or failed, the glitches with code, range and message, and the text a roundtrip printed. Scripts whose own glitches differ are listed too.

## The semantic asserts through the queries

`testcompare -sema <path>` runs the Legacy runner as `test` does, so through semantic analysis, and the queries run each `assert_semantic_error` and each `assert_valid` as well as the parser asserts.

- The body of an assert is analyzed as the Legacy runner analyzes it: in a project of its own, as a snippet of a package of its own, beside the built-in package of the open project, or beside all of its packages for `<depends_on_library>`.
- The package macros at the top of a body make what the Legacy runner makes of them (`ProcessTopLevelModules` in `Private/TestScript/LegacyVerseTestScriptCmd.cpp`, `TestAssertBodyQuery` in `Private/TestScript/TestScriptQueries.cpp`). A `vpackage` is another package of the project, with what the macro states: its name and Verse path, `?Role`, `?Scope`, `?Dependencies`, `?VerseVersion`, `?UploadedAtFNVersion` and the others. A `vmodule` is a module, a `snippet` a snippet and a `script` a script snippet, of the package or module they are written in, or of the body's own package. What the runner reports of a macro of the wrong form, the queries report with the same code, message and range. So also what Legacy reports of packages that depend on each other, with different roles (3676) or with one that allows native definitions (3677): at the `vpackage` macro of the first package of the compilation unit (`MakeCompilationUnits` in `Private/Compiler/DesugarQueries.cpp`).
- A snippet with no name is `Snippet<N>` and a script `Script<N>`, the Nth of its body. The Legacy runner counts those of the whole run, which a query of one body cannot know, so for `testcompare` the host names the runner's snippets the same way before a body is analyzed (`CNameBodySnippets` in `Private/TestScript/LegacyTestScriptHost.inl`). A snippet whose macro states its name keeps it, one named `Snippet1` too. `test` runs the runner as it is.
- The glitches the queries report of an assert are ordered by the line and column where the range of each begins, then by code (`SortByPlace` in `Private/TestScript/TestScriptQueries.cpp`). An `assert_semantic_error` passes if the codes in that order are the codes it lists, in the order it lists them, as the mainline runner compares what the legacy compiler reports in its order (`ProcessAssertBuildError` in `Private/TestScript/LegacyVerseTestScriptCmd.cpp`). It is counted as passing only if the glitches are also those Legacy has: code, range and message, in any order.
- The queries read a script with the lines the override file gives it ("The override file" below). An assert with an entry is counted on a line of its own, by the reason of its entry. With a `phase` or `decided` entry it is counted as passing if the queries pass it with its new line, and neither its result nor its glitches are compared with Legacy's. One that does not pass is still checked against its new line: a glitch whose code the new line does not list, a code it lists counted as often as it lists it, counts with the glitches only the queries report, and fails the run. With an `order` entry it is compared as any other assert. Before the totals, a run lists each assert with a `phase` or `decided` entry, with its reason, script and line, what the entry makes of the head of the assert (`assert_valid -> assert_semantic_error(3588)`) and whether it passes. A line of the totals counts the asserts that are an `assert_valid` in their script and an `assert_semantic_error` by such an entry: code that is valid for Legacy and passes as an error. The last two lines say how many of the asserts that pass do so with such an entry.
- An `assert_valid` passes if the queries report nothing. The queries report nothing for code they do not analyze yet, so until they analyze all a body has, one that passes shows only that they have no glitch for that valid code.
- Checks say what they do not analyze: of the values in type positions, the parameter defaults, the block clauses of a body, the function bodies, the values of data, the compat constraints, the super types of a class, the name, qualifier, conflict and dependency checks of a definition, and the validation of a function, of data, of a `using`, of a class (its members, its super types, `persistable`), of a union, of an override and of the uses of a definition where one of its parts is not made (`FSnippetGlitches::NotHandled` in `Private/Compiler/GlitchQueries.h`). An assert has them (`FTestAssertResult::NotHandled`): one that does not pass is printed with them, as `parameter defaults at (R,C) are not handled`, and one line counts the asserts that pass with one, `N asserts that pass have a part that is not handled (values in type positions, parameter defaults, block clauses, function bodies, compat constraints, super types, definition names, qualifiers, conflicts, dependencies).` They do not change whether an assert passes, nor any other count. `sema` prints the same checks as facts of the queries, `R:C  parameter defaults: not handled`, which `semacompare` shows as `queries only`.
- An assert of any kind where the queries report a glitch Legacy does not is counted on a line of its own, and for a single script listed with those glitches. The run fails when the count is not 0. An assert with a `phase` or `decided` entry is not counted there. The queries report 3557 of each class that inherits from itself, the legacy compiler of the one class of a ring it validates first: each assert over a ring of two or more classes has a `decided` entry that lists a 3557 per class. The same of classes of functions that are super types of each other: 3590 or 3599 per class, where the legacy compiler reports the one it comes to first.
- Where Legacy reports the 3552 of a type variable in the type of a `var` member more than once, with the same range and text, the lines are taken as one on both sides (`GetGlitchesWithoutRepeatedVarUse` in the host). The legacy compiler reports it once for each object it has of the member's class, the queries once ("The uses of a function's type variables in its type" in `SemanticAnalysis.md`). An assert that passes by that is counted as passing and on a line of its own, for a single script it is listed, and the results file has it as passed by the queries.
- An `assert_valid` with arguments (47 in the suite, in `Attributes/deprecated.versetest`, `Attributes/deprecated_override_counts.versetest`, `Attributes/experimental.versetest` and `TypeAliasResolution.versetest`) is run since 2026-12-14. `?CurrentFNVersion` is the current version of the project the queries make of the body, as it is of the build the runner makes (`ProcessAssertValid`). `?ExpectUseOfExperimentalDefinition`, `?ExpectUseOfDeprecatedDefinition` and `?ExpectUseOfDiscontinuedDefinition` say whether the build tracked a use of each kind: an assert that reports no glitch passes if the uses the queries tracked (`FTrackedUse` in `Private/Compiler/GlitchQueries.h`, added by `ValidateDefinitionUseOrOverride` in `Private/Compiler/DefinitionUseChecks.cpp`) are those it expects, and for each that is not it has the error the runner reports, which `testcompare -sema` prints under each side of the assert for a single script. Both runners record, of an `assert_valid` that built, the kinds of use its build tracked and those errors (`FTestAssertResult::Uses` and `Errors`; the Legacy runner through `RecordExpectedUse`), and an assert with such an error fails on that side: the pass that is compared has the arguments on both sides, and Legacy passes each of the 47. An `assert_valid` that built on both sides and where the queries track a kind of use Legacy does not, with arguments or with none, is a difference: it is printed with `differs` and counted on the `differences` line. A kind only Legacy tracks is none: a use in code the queries do not analyze yet is not tracked, so an assert that expects one does not pass, and one that expects none passes as any `assert_valid` does. Of the 47, 36 pass. The 11 that do not expect a use that is in a function body no query analyzes (8) or in a `using` with `@deprecated`, of which no check is made (3).
- An `assert_valid` with an argument of a name or a value the runner reports is run with that argument left out, as the runner runs it (`ProcessAssertValid`); what the runner reports of the argument, an error of the script, is not reported.
- Not run by the queries, and so not passing: an `assert_valid` whose clause has what is no named argument, which the runner does not run either (none in the suite), an assert inside `toggle_compile_features`, whose features are settings of the Legacy build (`STestFeatures`) that the queries have no input for, and an assert whose body has an assert that is evaluated inside a `snippet`, which the runner makes a function of (`ProcessEvaluationAssertMacro`). The suite has none of the second kind.
- The parser asserts are compared as without `-sema`. The scripts' own glitches are not: Legacy's are then those of the whole build.

It prints a line for each script that has an `assert_semantic_error`, one for a script whose `assert_valid` do not all pass and one for a script with a glitch only the queries report, then the totals. For a single script it also lists each assert that does not pass, with the glitches of both sides. On the 963 files, as of 2026-12-13, in about 4 minutes:

```
Queries: 1173 asserts from 963 files, 0 failed.
  File system: 1066 file reads (6963072 bytes), 5 directory scans, 0 existence checks
  Queries: 2010322 run, 0 reused after checking what they opened, 2560066 requests reused a finished result, 12926 reused one in progress
0 differences between Legacy and the queries.
0 asserts where the queries report a glitch Legacy does not.
85 asserts with an entry of the override file: phase 0 (0 pass), decided 7 (3 pass), order 78 (78 pass); 0 asserts need a new `order` entry; 0 errors of the override file.
0 asserts that are an assert_valid in their script are an assert_semantic_error by a `phase` or `decided` entry of the override file.
0 asserts that pass where Legacy reports the 3552 of a type variable in a `var` member more than once, with the same range and text, taken as one line.
assert_semantic_error: 2462 of 4339 pass through the queries with the glitches Legacy has, 0 not run by the queries; 3 of the 2462 pass with the line of a `phase` or `decided` entry of the override file.
assert_valid: 2098 of 2109 pass through the queries with the glitches Legacy has, 0 not run by the queries; 0 of the 2098 pass with the line of a `phase` or `decided` entry of the override file.
```

The count of an `assert_semantic_error` or `assert_valid` line is the total: it has the asserts that pass with the glitches Legacy has and those that pass with the line of a `phase` or `decided` entry, which the end of the line counts. Above the totals the run lists the asserts with such an entry:

```
Asserts with a `phase` or `decided` entry of the override file, which are not compared with Legacy:
  decided: Bugs/SOL-3422-CyclicInterfacesAndClasses.versetest:4: assert_semantic_error(3557, 3523) -> assert_semantic_error(3557, 3557, 3523): does not pass
  ..
  decided: Classes/SelfInheritance.versetest:5: assert_semantic_error(3557) -> assert_semantic_error(3557, 3557): passes
```

The exit code is 1 until every `assert_semantic_error` and `assert_valid` passes. The parser comparison is right if the first line and the `0 differences` line are as above; that line also counts each `assert_valid` where the queries track a kind of use Legacy does not. The line after them has to be 0: a glitch only the queries report is a fault of a query. The last two counts of the line of the override file have to be 0 too: an assert that needs a new `order` entry does not pass until it has one, and an error of the override file fails the run.

## The override file

`TestProjects/VerseTestScript/AssertOverrides.txt` lists the asserts of the test scripts whose line the queries read as another line. The Legacy runner always runs a script as it is on disk, and a script is never edited for the queries: where the queries are meant to report something else than a script expects, an entry states what they are meant to report. The file is a tool of the time in which the two compilers are compared, and each entry is to be reconciled with the scripts later.

An entry is four lines:

```
# order: the codes by place
@ Interface.versetest:215
- assert_semantic_error(3532, 3591, 3532):
+ assert_semantic_error(3591, 3532, 3532):
```

- `# <reason>: <a few words>`. The reason is `phase`, `decided` or `order`, below. Of a `phase` or `decided` entry the words say what shows it, and cannot be left out.
- `@ <script>:<line>`: the script's path under `Engine/Source/Programs/VerseTestScriptCmd/Tests`, with `/`, and the line of the script, counted from 1.
- `- <old line>`: the line as the script has it, in full. Everything after `- ` is the line: tabs and spaces at its start and end too, and any character a line can have. The line ending is not part of it.
- `+ <new line>`: the line the queries read in its place, in full. The whole line is replaced, so an `assert_semantic_error` can become an `assert_valid`, or the reverse. An entry changes the head of the assert alone: its name, with its specifiers, and its clause in parentheses. What the line has after the head, as the start of the body, the new line restates as it is, and `AssertOverridesQuery` rejects an entry whose two lines differ there.

Between entries, an empty line and a line that starts with `#` are comments. A line of a script has one entry at most, and an entry is for the line where an `assert_semantic_error` or an `assert_valid` starts. `Scripts/AddOrderOverrides.py` writes the entries in the order of their script and line, and keeps the comments before an entry with it.

The reasons, and there is no other:

- `phase`: what the script expects comes from the phases of the legacy compiler: a glitch it reports because of the order it analyzes in, or code it accepts because a check ran early. The queries' answer stands, and the words name the place of the Book of Verse or the Legacy code that shows it.
- `decided`: a difference between the queries and the legacy compiler that was decided, which the words name. Today: a ring of classes is reported on each class (`InheritanceClosureQuery` in `Private/Compiler/TypeScopeQueries.cpp`).
- `order`: the queries report the codes the script lists, in the order of their places and not in the order the script lists them. The old line is an `assert_semantic_error`, and the new line is the old line with its codes, each a number, in that order, and nothing else changed: `AssertOverridesQuery` rejects an `order` entry of another form.

**An entry never passes an assert the queries get wrong.** A fault of the legacy compiler that its phases do not cause is mirrored by the queries, and where the queries miss a glitch or report one too many they are fixed. A change to the queries that changes what an overridden assert reports revises or removes the entry with it.

An entry states what the queries are meant to report, so its assert may not pass yet. In `decided 7 (3 pass)` of the line of the override file, 7 asserts have a `decided` entry and the queries pass 3 of them with their new lines. The other 4, of `Bugs/SOL-3422-CyclicInterfacesAndClasses.versetest`, list a 3523 beside the two 3557 that the queries do not report yet: they are counted as not passing, and what the queries do report of them is among what their new lines list.

How it is read (`Private/TestScript/AssertOverrideQueries.cpp`):

- `AssertOverridesQuery` reads the file through the engine, as every file a query reads, and `ScriptAssertOverridesQuery` gives the entries of one script. `TestScriptQuery` parses the text `TestScriptTextQuery` makes of the script: its bytes, with the line of each entry replaced by the new line. Every assert of the script is then read from that text, so the columns of what follows on a replaced line can differ from Legacy's. A script with no entry is read as it is.
- A change of the file reruns `AssertOverridesQuery` and `ScriptAssertOverridesQuery` of every script, and then `TestScriptQuery` and what it asks only of the scripts whose entries are not what they were.
- `testcompare` prints an error and fails, exit code 1, for each of these, and counts them at the end of the line of the override file. No entry is ever skipped:
  - a line of the file that is no comment and no part of an entry, an entry with no reason or with another form than above, a second entry of one line, a new line that is the old line, an old or a new line that does not start with the head of an `assert_semantic_error` or an `assert_valid`, a new line that differs from the old line after that head, an `order` entry of another form than above;
  - an old line that is not at its line of the script, byte for byte. The line is then read as the script has it;
  - a line where no `assert_semantic_error` or `assert_valid` starts at the top level of the script, an assert the queries do not run, or a script that has errors with its new lines;
  - a script under the path given to `testcompare` that did not run: a misspelt path. The script of an entry is matched to the scripts that run ignoring case, so two entries that spell one script in two ways are both entries of it.
- The identifier dump of the body of an overridden assert is compared with Legacy's as any other, unless the entry moves the body: the two lines differ in length and the body starts on the assert's line. The places of the two sides then differ, the body is not compared, and the `idents:` line counts it at its end.

### Adding `order` entries

`testcompare -sema` prints a line for each `assert_semantic_error` whose glitches through the queries are those Legacy has, in any order, and that fails all the same: the script lists the codes in another order than that of their places. The line has the script, the assert's line and the codes in the order of their places:

```
  order: Interface.versetest:215: 3591, 3532, 3532
```

`Scripts/AddOrderOverrides.py` makes the entries of these lines. Run the suite into a file, then the script on that file, then the suite again:

```
Engine\Binaries\Win64\VerseTestIncremental.exe VerseTestScript -run="testcompare -sema Engine/Source/Programs/VerseTestScriptCmd/Tests" > log.txt
python Engine\Source\Programs\VerseTestIncremental\Scripts\AddOrderOverrides.py log.txt
```

- For a line with no entry it adds one. For a line whose `order` entry no longer gives the order the queries report, it gives the entry its new line. It reports, and leaves alone, a line with a `phase` or `decided` entry: revise that by hand.
- It only ever restates the codes the line lists: where the queries report other codes than the script lists, no `order:` line is printed, and no entry is the answer.
- The line of the override file ends with how many asserts need a new `order` entry. As of 2026-12-14 the file has 78 `order` entries: of the 2459 asserts that passed with the codes compared in any order, 78 list them in another order than that of their places.

## The identifiers of the assert bodies

`testcompare -idents <path>` runs as `-sema` does. Both sides also list each identifier in a signature, value domain, type alias, super type list, `using` operand or specifier, and in the value domains, signatures and specifiers of the members of a class, struct or interface, of the body of every `assert_semantic_error` and `assert_valid`, with the definition it means (`SemanticAnalysis.md`, "Identifier dump"). Both sides also list each place of the expression that is the value of a data definition, the body of a function or an attribute that is a macro call or a call, and the identifiers under it (`SemanticAnalysis.md`, "Expression places in the dump" and "Attribute arguments: the archetype of a class of the source").

- A body `-sema` does not run is not built. Since 2026-12-14 the 47 `assert_valid` with arguments are run, so the suite has no such body.
- A body whose assert has an entry of the override file that moves it is not compared ("The override file" above; 3 in the suite). The `idents:` line ends with their count.
- The lines are of every snippet of every package of the body that the compiler analyzes. Legacy's side lists each package by the Vst it is made of, as two packages of a body can have one name.
- A line is `same`, `different`, `not handled` (no query resolves the name through the lookup yet; the reason is counted), `legacy only` or `queries only`. The queries' `error (<d>)`, a definition the caller rejects, is the same as Legacy's `error`, and as Legacy's `<d>` if the body has an error for Legacy. Where the queries print `definition` as the kind of a definition (a `union`, 139 lines, and the key and the value of `Key -> Value : Domain` in a `for`, 7), the kind is not compared. For a single script every line is listed, otherwise those that are not `same` or `not handled`.
- A line is `expected` where the queries make an error of a use that found, beside another definition of its name, a local written after it, and Legacy, which has not made the local where it analyzes the use, means the other definition ("The lookup of a local over lists collected up front, and the ambiguity rules of locals" in `SemanticAnalysis.md`). The code is invalid on both sides. The `idents:` line ends with their count and the reason, `use before a local`, before the bodies not built.
- A line is also `expected` where it is an identifier of the value domain of a variant of a union and Legacy's side is `unresolved`: Legacy keeps no analyzed node of that value domain, so it has no answer to compare with what the queries resolve ("Unions: the declaration" in `SemanticAnalysis.md`). The reason is `value domain of a union variant`.
- The value domain of a local is a type position: its identifiers, and no place. Where it evaluates to no type on Legacy's side, as a function that is the type of a local, a number or an error, Legacy's nodes of it are listed at their places, and the queries list theirs where their analysis kept the nodes of the value domain ("The type of a local that is a function, is no type or names a local" in `SemanticAnalysis.md`). Such a place that the queries have no line at, in a root they do not handle, is `not handled`, counted as `value domain`, and not `legacy only`.
- The last line is the total. As of 2026-12-13, on the 963 files, in about 4 and a half minutes:

  ```
  idents: 26561 same, 0 different, 13155 not handled (attribute arguments 1135, attribute of class 149, attribute of definition 106, attribute of enumeration 1, attribute of function 51, attribute of module 45, body 7852, compat constraint 1043, data use 8, definition form 437, dotted name 9, expression 433, function scope 1, invalid expression 418, more than one 31, nothing found 38, signature 604, super type 28, super type scope 40, used in its own body 15, using operand 3, using scope 8, value 700), 0 legacy only, 0 queries only, 0 expected, 47 bodies not built, 3 bodies not compared with an entry of the override file that moves them
  ```

- After it is the total of the places of expressions. As of 2026-12-13, on the 963 files, where the `idents:` line is `26561 same, 0 different, 13155 not handled` (700 of them `value`, the identifiers under data values no query analyzes; 7852 `body`, those under the bodies of functions no query analyzes; 1135 `attribute arguments`, those under the attributes with arguments no query analyzes), `47 bodies not built`:

  ```
  exprs: 11879 same, 0 different, 29015 not handled (attribute arguments 3034, body 18073, invalid expression 6508, value 1400), 0 legacy only, 0 queries only, 19 same but for an instantiated type of Legacy
  ```

  The 11879 `same` are the places of the values and the bodies the queries analyze, a number, a character, a string, an identifier, `external{}`, a code block and a tuple under any required type, a value with a name in the argument of a call, a local with a declared type or with the type of its value and a use of it, a call of a built-in function, an operator that is a call of an operator function (`-`, `*`, `/`, a negation, `<`, `<=`, `>`, `>=`), a `var` local, its read and `set` of it and of a `var` member of the function's class, in the default of a member a `final` member of its class and the read of a `var`, in a body a parameter, a call of one function and of the one its argument chooses among several, in a method `Self`, a member of the class and the read of a `var`, and a member of a value of a class, an interface, a struct or an instance of a parametric class, read, set, called or not called, with `(super:)Name`, in a body a `return` and a `defer{..}`, an archetype of a class or a struct with its arguments, `not`, `and`, `or`, `option{..}` and `logic{..}`, `if`, `loop{..}` and `break`, a call of a function with type variables and the body of one, `X?`, `X[..]`, `X(0)` of a tuple, `array{..}` and `map{..}`, and `for`, and of the attributes that are the archetype of a class of the source, where both sides have the same analyzed nodes; the identifiers under them are read from the analyzed tree and are `same` on the `idents:` line. A place is `not handled: value` under a value and `not handled: body` under a body no query analyzes, `not handled: attribute arguments` under an attribute with arguments no query analyzes, and `not handled: invalid expression` under one the queries reported an error of. The value domain of a definition under a value or a body is no place: it is in type position, and has a line per identifier. That no place is `legacy only` or `queries only` shows the rest: the two desugarers map the nodes of every value and body to the same Vst nodes, and every analyzed node of Legacy is at one of them. The last count of the line is of the `same` places with a type Legacy holds as an instantiated type, of which its side of the dump prints the type it stands for ("Members of a value" in `SemanticAnalysis.md`).
- The run fails if a line of either kind is `different`, `legacy only` or `queries only`. All are 0; the last two would be bugs of the dump.

`Scripts/TestMatrix.py` runs `testcompare -sema -results=<file>` and makes the test matrix page for Leela from the results. With `LEELA_API_TOKEN` set it posts the page; without it, it writes the page and its images to `--out`.

## Semantic analysis through the queries

`TestProjects/SemaCorpus` has every form of code the queries analyze today. `semacompare` lists each fact the queries find of its data definitions and functions, of the members and super types of its classes and enumerations, the access level of each member and the type of each data member and signature of each method, whether each has a value or a body, who can write each `var`, of the specifiers of each definition and what they say of a class and an enumeration, of the built-in definitions of a module, of the parts and the definitions of each module, the access level of a module and of a definition of every kind in one, and what the digest reads of a class, a type alias, an import and a scoped level, next to what the Legacy compiler finds, then the relations between the types of adjacent definitions, with their join and meet, what each identifier resolves to, and the text of the package's digest:

```
Engine\Binaries\Win64\VerseTestIncremental.exe SemaCorpus -run="legacybuild;semacompare Main"
```

A passing run, as of 2026-12-14: exit code 0, `SUCCEEDED: 0 errors` from `legacybuild`, no fact line that is `legacy only`, `queries only` or `not handled`, and the last five lines

```
57989 of 57989 Legacy facts are the same, 0 are only from the queries
relations: 30965 same, 0 different, 329 not handled (instances of one parametric class 69, return type that is a flow type 260), 0 legacy only, 0 queries only, 59 expected (flags of an instance's argument 59), 465 same but for a flow type of Legacy
idents: 19789 same, 0 different, 12 not handled (body 12), 0 legacy only, 0 queries only, 0 expected
exprs: 17186 same, 0 different, 24 not handled (body 24), 0 legacy only, 0 queries only, 14 same but for an instantiated type of Legacy
digest: 8772 same, 0 different, 88 not handled (a `using` of a module with a definition that is not handled 1, the variance members of a parametric class 87), 0 legacy only, 0 queries only
```

The second is of the relations between the types of adjacent definitions, with whether the two are distinct and their join and meet, which are tallied apart from the facts: each `not handled` is a relation, a join or a meet the queries do not answer yet, by what it waits for, and its `different`, `legacy only` and `queries only` are 0. Its `expected` are the lines where the queries have another answer than the legacy compiler by a rule the two do not share, by reason: the legacy compiler relates the `castable` and `concrete` flags of the arguments of two instances of a parametric class, and the queries do not. A line is `expected` only where the two types have such a pair and the legacy compiler says no where the queries say yes, or their join or meet differs at such an instance alone; any other line with two answers is `different`, and whether two such instances are distinct is not handled where one is a subtype of the other. The last count is of the `same` lines that are so once each flow type of the legacy compiler's text is its child ("The flags of an instance's argument" in `SemanticAnalysis.md`). The third and fourth are of the identifier dump: what each identifier resolves to, and the analyzed nodes at each place of the value of a data definition and of the body of a function, on both sides. Their `different`, `legacy only` and `queries only` are 0. A value or a body is `not handled` until a query analyzes it, and so is an attribute that is a macro call or a call, with the reason `attribute arguments`. The last count of the fourth is of its `same` lines with a type the legacy compiler holds as an instantiated type, its lazy form of a type with arguments substituted: its side prints the type it stands for ("Members of a value" in `SemanticAnalysis.md`). The fifth is of the text of the package's digest: each line of the unfiltered digest the queries make (`PackageDigestQuery`, which `sema` prints) next to the one Legacy's generator makes (which `legacyast` prints), joined by the definition the line is of and not by where it is. Its `different`, `legacy only` and `queries only` are 0, and each `not handled` is a line of a definition the queries do not print yet, by what it waits for: a `# not handled: <reason>` line in the queries' text says so of one definition.

The project also has the package `Digest`, which is compiled from its digest and which `Main` names definitions of. `semacompare Digest` ends with `306 of 306 Legacy facts are the same, 0 are only from the queries`, an `idents:` and an `exprs:` line with 0 different, and `digest: 45 same` with nothing else. The package `Unseen`, which no package depends on, has definitions of names `Main` and `Digest` define: `Main` means the ones of the packages it sees. The package `Attributes`, at a Verse path of Epic's, defines the attribute classes `Main` uses: `semacompare Attributes` ends with `574 of 574 Legacy facts are the same, 0 are only from the queries`, and the four lines after it with 0 different.

`semacompare` fails the host, exit code 1, where the `relations:`, `idents:`, `exprs:` or `digest:` line has a `different`, `legacy only` or `queries only` count above 0. So does a glitch fact of the queries that Legacy has no glitch of the code of at the place: the first line then has `, N glitches that Legacy does not report`. The 3588 of a use before a later local that Legacy reports the 3532 of is the one such glitch that is expected, and is counted among the `expected` of the first line. Any other fact line that is `legacy only`, `queries only` or `not handled` does not fail it, so read the first line. An `idents:` line can have `, N known difference (..)` after its `queries only` count: lines where the queries are known to have no answer and Legacy has one, which do not fail the run ("The `expected` categories of the comparison, by place" in `SemanticAnalysis.md`). `DoSemaWork.md` has how the corpus grows and what to run before a change to semantic analysis is submitted.

## Tracing the queries

Every run writes a `.utrace` file with an event for each start, resume, suspend, wake and end of a query's execution (`Private/QueryEngine/QueryTrace.h`). `-notrace` turns it off, and `-trace=<channels>` names other channels than `VerseQuery`. Each run writes a file of its own, `<project>_<start time>.utrace` in `Engine/Programs/VerseTestIncremental/Saved/Traces`. `-tracefile=<path>` names another file, and the start time is added to that name too. `-trace` takes any channels of Unreal Trace, so `-trace=VerseQuery,cpu,log` gives a file Unreal Insights shows as well.

```
Engine\Binaries\Win64\VerseTestIncremental.exe Incremental.C -run="build"
```

`VerseQueryTraceView` (`Engine/Source/Programs/VerseQueryTraceView`) lists the files of that directory, the newest first, and opens each in a tab. `-File=<path>` opens a file from elsewhere, and its directory is listed from then on. In a tab, each execution is a bar from its start to its end, on the first row that is free at its first turn, solid while the query runs and faded while it is suspended. A graph above the rows has two lines: the executions the session holds, and those of them that are ready to run or running.

```
Engine\Build\BatchFiles\Build.bat VerseQueryTraceView Win64 Development -WaitMutex
Engine\Binaries\Win64\VerseQueryTraceView.exe
```

## What is not tested

- Through the queries, only the parser asserts, `assert_semantic_error` and `assert_valid`. An `assert_valid` is analyzed as far as the queries go, not through IR generation as the runner does, and the queries report nothing for code they do not analyze yet: what it tests today is that they report no glitch for valid code.
- Asserts inside `toggle_compile_features` are not run on the query side, nor is the locus validation Legacy applies to each parsed snippet, nor its errors for a malformed assert macro. Those for a malformed `vpackage`, `vmodule`, `snippet` or `script` macro of a body are reported.
- BPVM. The host targets the Verse VM only: its target sets `bUseVerseBPVM = false`, which is what the Legacy copy compiles for, and the queries filter for the Verse VM. Code under `bp_vm_only{}` and `verse_vm_todo{}` is filtered out on both sides.
- `test` does not run the asserts under `toggle_compile_features` with `ExportMetadata`.

## After a sync

The Legacy copies go stale when mainline changes. `LegacyMaintenance.md` has the steps that bring them level, and the counts to compare with the mainline runner's.
