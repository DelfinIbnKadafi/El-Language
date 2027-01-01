# El Language (Ellang)

**El Language**, also known as **Ellang**, is a high-level programming language implemented in C. Source files are compiled into bytecode and executed by **ELVM (El Virtual Machine)**, the language's own runtime.

El is designed around readable syntax, explicit types, predictable scope rules, and a small runtime that can be extended through native plugins.

<p align="center">
  <img src="logo.png" alt="El Language logo" width="180">
</p>

<p align="center">
  <a href="https://el-lang.my.id/">Documentation</a> ·
  <a href="https://github.com/DelfinIbnKadafi/El-Language/releases">Releases</a> ·
  <a href="https://github.com/DelfinIbnKadafi/EL-Library">Library repository</a>
</p>

## At a glance

| Area | Capabilities |
|---|---|
| Execution model | Source code is compiled to bytecode and executed by the standalone ELVM runtime. |
| Core types | `int`, `float`, `bool`, `str`, and `dict`. |
| Structured data | Fixed-size arrays, nested dictionaries, and arrays of dictionaries. |
| Functions | Typed parameters, inferred return types, array and dictionary values, and recursion. |
| Control flow | `if` / `else if` / `else`, `for`, and `while`. |
| Code organization | Source inclusion with `module` and reusable libraries with `library`. |
| Extensibility | Native functions can be provided by C-compatible plugins through the EL Plugin API. |
| Diagnostics | Compile-time and runtime errors include the source file and line. |

## Why El?

- **A dedicated runtime.** El uses its own bytecode format and virtual machine rather than relying on a browser or JavaScript runtime.
- **Readable block syntax.** Blocks use indentation and `=` to open a block, keeping control flow visually distinct.
- **Explicit, checked types.** Variable declarations and function signatures use types. The compiler checks many type and argument errors before execution; dictionary entries are checked when their runtime values are read.
- **Predictable scope rules.** El does not allow variable shadowing. A name that is already visible cannot be redeclared in a nested scope.
- **Independent function call frames.** Each function call receives its own local-variable storage, so recursive calls do not overwrite one another's local state.
- **Built-in structured data.** The `dict` type supports string keys, mixed value types, nested dictionaries, and insertion-order iteration.
- **Native extensibility.** Libraries can register native functions through the plugin API, allowing El programs to integrate with platform capabilities and external systems.
- **Source-aware errors.** Compile-time and runtime diagnostics identify the file and line associated with the problem.

## A first program

Save the following as `hello.ell`:

~~~el
function factorial(var int n) =
  if(n <= 1) =
    return 1;
  return n * factorial(n - 1);

var str[32] name = input "What is your name? ";

print format("Hello, %s!", name);
print format("factorial(5) = %d", factorial(5));
~~~

Run it with ELVM:

~~~sh
elvm hello.ell
~~~

## Language overview

### Types and variables

El provides `int`, `float`, `bool`, `str`, and `dict`. Strings can declare an explicit maximum length; when no size is given, the default maximum is 255 characters.

~~~el
var int age = 21;
var float rating = 9.5;
var bool isOnline = true;
var str[32] name = "Delfin";
var dict user = {"name": "Delfin", "age": 21, "active": true};

print user["name"];
print user["age"];
~~~

A declared `int`, `float`, `bool`, or `str` variable without an initial value contains `NONE` until assigned. A `dict` declaration creates an empty dictionary. Dictionary entries can independently hold `NONE`.

### Control flow

~~~el
for(var int i = 0; i < 5; i++) =
  if(i < 3) =
    print "small";
  else =
    print "big";
~~~

### Functions and recursion

~~~el
function fibonacci(var int n) =
  if(n <= 1) =
    return n;
  return fibonacci(n - 1) + fibonacci(n - 2);

print fibonacci(8);
~~~

### Arrays

Arrays use zero-based indexing. Their size is declared explicitly, and values can be initialized individually or broadcast to every element.

~~~el
var int scores[3] = {90, 85, 100};
var int repeated[3] = 7;

print scores[0];
print repeated[2];
~~~

Arrays of `int`, `float`, `bool`, and `str` can be passed to and returned from functions by value. Arrays of `dict` are also supported for storage and indexing, but cannot currently be passed to or returned from functions; see the [dictionary reference](https://el-lang.my.id/).

### Dictionaries

Dictionaries use string keys and can store `int`, `float`, `bool`, `str`, `NONE`, or another dictionary. Key order is preserved, and lookup uses a hash index.

~~~el
var dict profile = {
  "name": "Delfin",
  "active": true,
  "details": {"city": "Jakarta"}
};

profile["score"] = 9.5;

if(has_key(profile, "name")) =
  print profile["name"];

print profile["details"]["city"];
print len(profile);
~~~

Dictionaries can be nested, copied, passed to functions, and returned from functions. Dictionary parameters and return values are passed by value.

### Modules, libraries, and plugins

Use `module` to include another El source file. Use `library` to load a reusable library installed next to the ELVM executable.

~~~el
module "math_utils.ell";
library "mathx";

print square(4);
~~~

Libraries can also bundle native plugins (`.dll`, `.so`, or `.dylib`) that register functions for El programs. The `ellib` tool manages library installation.

## Architecture

El follows a compact source-to-bytecode execution pipeline:

~~~text
source.ell
    |
    v
  Lexer  -> tokens
    |
    v
  Parser -> bytecode
    |
    v
  ELVM   -> program output
~~~

| Component | Implementation | Responsibility |
|---|---|---|
| Lexer | `src/lexer.c`, `src/lexer.h` | Converts source text into tokens. |
| Parser and compiler | `src/parser.c`, `src/parser.h` | Parses syntax, checks types and scopes, and emits bytecode. |
| Virtual machine | `src/elvm.c`, `src/elvm.h` | Executes bytecode, manages variables, function frames, and runtime operations. |
| Dictionaries | `src/dict.c`, `src/dict.h` | Implements ordered dictionaries and hash-based key lookup. |
| Native plugins | `src/plugin.c`, `src/plugin.h`, `src/elplugin.h` | Loads native libraries and exposes registered functions. |
| Source and library metadata | `src/source.c`, `src/json.c` | Tracks source locations and reads JSON library metadata. |
| Entry point | `src/main.c` | Loads a source file, starts compilation, and runs ELVM. |

## Installation

### Prebuilt releases

Download a compatible package or binary from the [Releases page](https://github.com/DelfinIbnKadafi/El-Language/releases).

- **Windows:** Use the setup package, or download the standalone ELVM executable. The setup also includes `ellib`.
- **Linux:** Use the Linux setup script or download the standalone ELVM binary. Make the setup script executable before running it.
- **Other environments:** Build from source when a compatible prebuilt package is unavailable.

### Build from source

The project uses a C99-compatible compiler and GNU Make. On Linux, the build also links the platform dynamic-loader library.

~~~sh
git clone https://github.com/DelfinIbnKadafi/El-Language.git
cd El-Language
make
~~~

The build creates `compiler/elvm` on Unix-like systems or `compiler/elvm.exe` on Windows.

Run a program:

~~~sh
./compiler/elvm hello.ell
~~~

On Windows, run:

~~~powershell
.\compiler\elvm.exe hello.ell
~~~

Check the runtime version:

~~~sh
elvm --version
~~~

For more detailed platform-specific instructions, see the [installation guide](https://el-lang.my.id/).

## Libraries

El libraries can contain source files, native plugins, or both. The library manager, `ellib`, can install packages from the official library repository or from a GitHub repository.

~~~sh
ellib install <library-name>
ellib install -g <username>/<repository>
~~~

Browse available packages at [library.el-lang.my.id](https://library.el-lang.my.id/) and see the [El Library repository](https://github.com/DelfinIbnKadafi/EL-Library).

Native plugins run with the same permissions as ELVM. Install plugins only from sources you trust.

## Performance

The repository includes a repeatable workload comparison in `tests/performance/`. Run it from the repository root in PowerShell:

~~~powershell
.\tests\performance\benchmark.ps1
~~~

The script runs the same workload five times per language and reports the median. The C program is compiled with GCC `-O2` before measurement. Wall time includes process startup but excludes C compilation; CPU time is process CPU time; CPU percentage is relative to one logical CPU; memory is peak working set. All implementations must produce matching output for the comparison to be considered valid.

### Recorded results

Test machine: Intel Core i7-4700HQ (4 cores / 8 threads), 8 GB RAM, Windows 10 Pro 10.0.19045.

Tool versions recorded for this run: ELVM 0.9.0, GCC 16.2.0, Python 3.14.7, and Node.js 24.22.1.

| Language / runtime | Median wall time | Median CPU time | Median CPU | Peak working set |
|---|---:|---:|---:|---:|
| El (ELVM) | 0.066 s | 0.031 s | 36.2% | 3.02 MiB |
| C (GCC `-O2`) | 0.045 s | 0.016 s | 35.0% | 1.97 MiB |
| Python | 0.308 s | 0.031 s | 11.7% | 6.84 MiB |
| JavaScript (Node.js) | 0.126 s | 0.109 s | 78.8% | 35.66 MiB |

Each program performs one million iterations with the same addition and conditional operations, and all produce `999982`. In this run, C had the shortest wall time, followed by El/ELVM, JavaScript, and Python. These results describe one workload on one machine; they are not a general ranking of programming languages. Startup overhead is significant for short runs, and results can vary with system load, power mode, temperature, and runtime versions. See `tests/performance/` for the exact benchmark programs and script.

## Current limitations

The documentation describes the current implementation, not a promise that every feature common in other languages is available. Notable limitations include:

- El does not define modulo (`%`), exponentiation (`**`), or bitwise operators. Exponentiation is available through the built-in `pow(base, exponent)` function.
- Strings do not support concatenation with the `+` operator.
- Whole dictionaries cannot be compared, and dictionary entries cannot hold arrays as values.
- Arrays of dictionaries cannot currently be passed as function parameters or returned from functions.
- Plugin API v1 does not support array arguments/results or callbacks from native plugins into El functions.

See the relevant language reference pages for detailed rules and error behavior.

## Documentation and project resources

- **Language documentation:** https://el-lang.my.id/
- **Source code and issue tracker:** https://github.com/DelfinIbnKadafi/El-Language
- **Releases:** https://github.com/DelfinIbnKadafi/El-Language/releases
- **Library manager and packages:** https://github.com/DelfinIbnKadafi/EL-Library
- **VS Code language support:** https://github.com/DelfinIbnKadafi/El-Language-Support

## License

El Language is distributed under the [Apache License 2.0](LICENSE).
