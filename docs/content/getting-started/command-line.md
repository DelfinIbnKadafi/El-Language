# Command-Line Usage

ELVM runs an El source file from the command line. The command-line interface currently supports a source-file argument and a version query.

## Run a source file

~~~sh
elvm <file.ell>
~~~

Example:

~~~sh
elvm hello.ell
~~~

When ELVM is built from the repository, run the executable from its output directory:

~~~sh
./compiler/elvm hello.ell
~~~

On Windows:

~~~powershell
.\compiler\elvm.exe hello.ell
~~~

## Print the version

Use `--version` to print the ELVM version and exit:

~~~sh
elvm --version
~~~

Example output:

~~~text
elvm version 0.9.0
~~~

The version shown depends on the ELVM binary being executed.

## Usage error

When no argument is provided, ELVM prints its usage:

~~~text
Usage: elvm <file.ell>
~~~

## Notes

- ELVM compiles the source file before executing its bytecode.
- Libraries are resolved relative to the directory containing the ELVM executable, not the current working directory. See [Library](content/modules/library.md).
- The current entry point does not define general-purpose command-line flags beyond the source-file argument and `--version`.

## Related

- [Installation](content/getting-started/installation.md)
- [Module](content/modules/module.md)
- [Library](content/modules/library.md)
