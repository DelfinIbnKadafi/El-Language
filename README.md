# El Language (Ellang)


**El Language**, or **Ellang**, is a custom programming language with clean, easy-to-read syntax, running on its own virtual machine called **ELVM (El Virtual Machine)**. Built from scratch in C, no external dependencies.

```el
function factorial(var int n) =
  if(n <= 1) =
    return 1;
  return n * factorial(n - 1);

var str[16] name = input "What's your name? ";

print "Hello,";
print name;
print factorial(5);
```

![El Logo](logo.png)

## What is El Language?

Ellang is a high-level language designed to feel familiar to anyone coming from C, JavaScript, or Python, while keeping its own rules simple and consistent:

- **Indentation-based blocks**, similar to Python, but using `=` to open a block instead of `:`.
- **Statically-ish typed** — types are checked at compile time, with automatic widening (`int` to `float`) and a universal `NONE` value for "no value yet", across every type.
- **No shadowing** — a local variable can never reuse a name still visible from an outer scope, removing a whole class of naming bugs.
- **Real recursion** — every function call, including a function calling itself, gets its own independent copy of its local variables through an actual call stack.
- **Clear errors** — every compile or runtime failure is reported as `file.ell (line) : message`, never a silent crash.

## Architecture

Ellang source code goes through three stages before it runs:

```
source.ell → [Lexer] → tokens → [Parser] → bytecode → [ELVM] → result
```

| Component | Files | Role |
|---|---|---|
| **Lexer** | `lexer.c` / `lexer.h` | Turns source code into tokens (keywords, identifiers, literals, operators, etc). |
| **Parser** | `parser.c` / `parser.h` | Parses syntax, checks types, resolves scope/variables, and compiles everything into bytecode. |
| **ELVM** | `elvm.c` / `elvm.h` | A stack-based virtual machine that executes the bytecode — variable storage, the call stack (for recursion), and every runtime operation. |
| **Dictionaries** | `dict.c` / `dict.h` | The `dict` type: text keys holding int, float, bool, str, NONE or another dictionary, with a hash index. |
| **Plugins** | `plugin.c` / `plugin.h` / `elplugin.h` | Loads native plugins (`.dll` / `.so` / `.dylib`) listed in a library's `library.json` and registers their functions. |
| **Entry point** | `main.c` | Wires the three together: reads the file, then runs lexer → parser → VM. |

A couple of the more important design choices behind it:

- **Compile-time scope tracking** — every block (`if`/`for`/`while`/`function`) gets its own scope through a cheap push/pop mechanism, with no runtime allocation needed just to track name visibility.
- **Real call frames for recursion** — a function's local variables live on a separate stack from globals, so recursive calls (`factorial`, `fibonacci`, etc.) never clobber each other.
- **Dynamically sized arrays and strings** — allocated with `malloc` as needed, with no upper limit beyond available memory.

## Example Code

### Hello World

```el
print "Hello, World!";
```

### Variables & Types

```el
var int age = 21;
var str[32] name = "Delfin";
var bool isOnline = true;

print age;
print name;
print isOnline;
```

### Conditionals & Loops

```el
for(var int i = 0; i < 5; i++) =
  if(i < 3) =
    print "small";
  else =
    print "big";
```

### Functions & Recursion

```el
function fib(var int n) =
  if(n <= 1) =
    return n;
  return fib(n - 1) + fib(n - 2);

var int i = 0;
while(i < 8) =
  print fib(i);
  i++;
```

### Arrays as Parameters & Return Values

```el
function sumOf(var int numbers[3]) =
  return numbers[0] + numbers[1] + numbers[2];

function makeArray() =
  var int result[3] = {10, 20, 30};
  return result;

print sumOf([1, 2, 3]);   // list literal
print sumOf(10);          // broadcast, every element becomes 10
print makeArray()[1];     // indexed directly, no need to store it first
```

### Interactive Input & String Comparison

```el
var str[16] answer = input "Continue? (y/n): ";

if(answer == "y") =
  print "Continuing...";
else =
  print "Cancelled.";
```


## Getting Started

Open https://el-lang.my.id/ for complete documentation of El Language.

## Performance benchmark

Comparison benchmarks are available in the `tests/` folder. Run this from the repository root in PowerShell:

```powershell
.\tests\benchmark.ps1
```

The script runs the same workload five times for each language and reports the median. The C program is compiled with GCC `-O2` before measurement. Wall time is measured from process start to finish (including interpreter/runtime startup, excluding C compilation); CPU time is the process CPU time, and CPU percentage is relative to one logical CPU (it can exceed 100% if the runtime uses multiple threads); memory is peak working set. All programs must produce matching output for the benchmark to be considered valid.

### Results

Test machine: Intel Core i7-4700HQ (4 cores/8 threads), 7.89 GB RAM, Windows 10 Pro 10.0.19045. Tool versions: locally installed ELVM (the command does not report a version), GCC 16.2.0, Python 3.14.7, Node.js 24.22.1.

| Language/runtime | Median wall time | Median CPU time | Median CPU | Peak working set |
|---|---:|---:|---:|---:|
| El (ELVM) | 1.024 s | 0.922 s | 90.9% | 3.05 MiB |
| C (GCC `-O2`) | 0.061 s | 0.016 s | 20.7% | 1.98 MiB |
| Python | 0.346 s | 0.063 s | 19.4% | 6.87 MiB |
| JavaScript (Node.js) | 0.123 s | 0.094 s | 74.8% | 35.77 MiB |

Each program performs one million iterations with the same addition and conditional operations; all produce `999982`. In this test, C had the shortest wall time, followed by JavaScript, Python, and El/ELVM. These results apply only to this workload and machine; they are not a general ranking of programming languages. Wall time includes startup, so launch overhead has a noticeable effect, especially on the short C run. Windows CPU-time accounting also has limited resolution for processes this short. Results may vary with temperature, background load, power mode, and runtime versions; run the script on your own machine to measure again.

## Installations

### Windows

Open release tab, select the latest or older version, download Windows setup or raw elvm exe file (It is recommended to download the windows setup).

Run the windows setup, and agree all of terms of service.

Run in PowerShell or another terminal with :

```shell
elvm file_name.ell
```

```shell
path_into_elvm.exe file_name.ell
```

If you download the windows setup, you also get ellib (El Library Manager).

Run it with :

```bash
ellib
```

### Linux

Open release tab, select the latest or older version, download linux setup or raw elvm binary file (It is recommended to download the linux setup).

Give permissions to linux setup with :

```bash
chmod +x linux-setup.sh
```

And then run the installer/setup with :

```bash
./linux-setup.sh
```

And run the elvm or ellib with same method with windows :

```bash
elvm file_name.ell
```

```bash
ellib
```

## License

[Apache-2.0 License](LICENSE)

Open source. Feel free to explore, contribute, and improve the language.
