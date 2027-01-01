# El Language (Ellang)

**El Language**, or **Ellang**, is a high-level programming language implemented in C. El source code is compiled into bytecode and executed by its own virtual machine, **ELVM (El Virtual Machine)**.

The language focuses on readable syntax, explicit types, predictable scope rules, structured data, and an extension model for native plugins.

![El Language logo](assets/logo.png)

## Key characteristics

- **Standalone bytecode runtime:** El programs run on ELVM rather than requiring a browser or JavaScript runtime.
- **Readable blocks:** `if`, `for`, `while`, and `function` blocks use indentation and `=` to open a block.
- **Checked declarations and calls:** Variables and function parameters have explicit types. The compiler checks many type errors before execution.
- **Predictable scope:** El does not allow variable shadowing, so a visible name cannot be redeclared in a nested scope.
- **Independent call frames:** Each function call has its own local-variable storage, enabling recursion without overwriting a previous call's local variables.
- **Built-in data structures:** Arrays and the `dict` type support structured data. Dictionaries use string keys, can be nested, and preserve key insertion order.
- **Native extensibility:** Libraries can load native plugins that register additional functions through the El Plugin API.
- **Source-aware diagnostics:** Compile-time and runtime errors identify the source file and line where the problem occurred.

## Supported data types

| Type | Description |
|---|---|
| `int` | Whole numbers. |
| `float` | Decimal numbers. |
| `bool` | `true` or `false`. |
| `str` | Text with a maximum length; the default maximum is 255 characters. |
| `dict` | A collection of string-keyed values. Values can be numbers, text, booleans, `NONE`, or nested dictionaries. |

`NONE` is the uninitialized value for `int`, `float`, `bool`, and `str` variables, and can also be stored in dictionary entries. A `dict` declaration creates an empty dictionary.

## A first program

~~~el
function factorial(var int n) =
  if(n <= 1) =
    return 1;
  return n * factorial(n - 1);

var str[32] name = input "What is your name? ";

print format("Hello, %s!", name);
print format("factorial(5) = %d", factorial(5));
~~~

Save the code as `hello.ell` and run it with:

~~~sh
elvm hello.ell
~~~

## Language features

### Variables and arrays

~~~el
var int age = 21;
var float price = 19.99;
var bool enabled = true;
var str[32] name = "Delfin";

var int scores[3] = {90, 85, 100};
print scores[0];
~~~

Array indexes start at zero. Arrays can be initialized with a list of values or with one value that is broadcast to every element.

### Dictionaries

~~~el
var dict user = {
  "name": "Delfin",
  "active": true,
  "address": {"city": "Jakarta"}
};

user["score"] = 9.5;

if(has_key(user, "name")) =
  print user["name"];

print user["address"]["city"];
print len(user);
~~~

Dictionaries support nested values, copying, arrays of dictionaries, and function parameters/returns. Dictionary parameters and return values are passed by value. See [dict](content/dictionaries/dictionary.md) for the complete reference and current limitations.

### Functions and control flow

~~~el
function is_adult(var int age) =
  return age >= 18;

for(var int i = 0; i < 5; i++) =
  if(is_adult(i + 18)) =
    print i;
~~~

### Modules, libraries, and plugins

~~~el
module "math_utils.ell";
library "mathx";

print square(4);
~~~

A `module` includes another source file. A `library` loads a reusable package from the library directory next to the ELVM executable. Libraries may also provide native plugins (`.dll`, `.so`, or `.dylib`).

## Execution architecture

~~~text
source.ell -> Lexer -> tokens -> Parser -> bytecode -> ELVM -> output
~~~

| Component | Source files | Responsibility |
|---|---|---|
| Lexer | `src/lexer.c`, `src/lexer.h` | Converts source text into tokens. |
| Parser/compiler | `src/parser.c`, `src/parser.h` | Parses syntax, checks types and scopes, and emits bytecode. |
| Virtual machine | `src/elvm.c`, `src/elvm.h` | Executes bytecode and manages runtime state. |
| Dictionaries | `src/dict.c`, `src/dict.h` | Implements ordered dictionaries and hash-based lookup. |
| Plugins | `src/plugin.c`, `src/plugin.h`, `src/elplugin.h` | Loads native libraries and registers functions. |
| Source and metadata | `src/source.c`, `src/json.c` | Tracks source locations and reads library metadata. |
| Entry point | `src/main.c` | Loads source, invokes compilation, and starts ELVM. |

## Getting started

- [Installation](content/getting-started/installation.md)
- [Command-Line Usage](content/getting-started/command-line.md)
- [Declaring Variables](content/variables/declaring-variables.md)
- [Functions](content/functions/functions.md)
- [Dictionaries](content/dictionaries/dictionary.md)

## Project links

- [El Language repository](https://github.com/DelfinIbnKadafi/El-Language)
- [Latest releases](https://github.com/DelfinIbnKadafi/El-Language/releases)
- [El Library repository](https://github.com/DelfinIbnKadafi/EL-Library)
- [Library catalog](https://library.el-lang.my.id/)

El Language is open source and distributed under the [Apache License 2.0](assets/LICENSE).
