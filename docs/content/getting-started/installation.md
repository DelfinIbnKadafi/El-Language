# Installation

Install ELVM from a prebuilt release or build it from source.

## 1. Download a release

Open the [El Language Releases](https://github.com/DelfinIbnKadafi/El-Language/releases) page and choose a package for your operating system.

- **Windows:** Download and run the Windows setup package, or download the standalone `elvm.exe`.
- **Linux:** Download the Linux setup script or the standalone `elvm` binary. For the setup script, make it executable before running it.
- **macOS or another environment:** If a compatible prebuilt package is unavailable, build from source with a supported C compiler and Make.

The Windows setup also installs `ellib`, the El library manager.

## 2. Build from source

The repository uses a C99-compatible compiler and GNU Make. GCC is the default compiler in the Makefile.

~~~sh
git clone https://github.com/DelfinIbnKadafi/El-Language.git
cd El-Language
make
~~~

The output is:

- `compiler/elvm` on Unix-like systems.
- `compiler/elvm.exe` on Windows.

On Linux, the build links the system dynamic-loader library because native plugin loading uses it.

## 3. Run a program

Save an El program as `hello.ell`:

~~~el
print "Hello, World!";
~~~

Run it from a terminal:

~~~sh
elvm hello.ell
~~~

When running the freshly built binary from the repository, use its path:

~~~sh
./compiler/elvm hello.ell
~~~

On Windows PowerShell:

~~~powershell
.\compiler\elvm.exe hello.ell
~~~

For the supported command syntax and version check, see [Command-Line Usage](content/getting-started/command-line.md).

## 4. Libraries (optional)

Libraries used with `library "name";` are searched in a folder named `library` placed next to the `elvm` executable, not in the directory from which you run the program.

~~~text
elvm
library/
  mathx/
    library.json
    core.ell
~~~

See [Library](content/modules/library.md), [Creating a Library](content/modules/creating-a-library.md), and [Plugins](content/modules/plugins.md).

## Related

- [Command-Line Usage](content/getting-started/command-line.md)
- [Library](content/modules/library.md)
- [Creating a Library](content/modules/creating-a-library.md)
