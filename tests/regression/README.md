# Regression Tests

These programs cover bugs reported in the ELVM 0.9.0 audit.

## Run

Build the compiler first:

```sh
make
```

Then run each fixture from the repository root:

```sh
./compiler/elvm tests/regression/array-parameters.el
./compiler/elvm tests/regression/abs-none.el
```

On Windows, use `compiler\elvm.exe` in place of `./compiler/elvm`.

## Coverage

- `array-parameters.el`: array parameter list literals, scalar broadcasts, and existing-array arguments for int, float, bool, and str.
- `abs-none.el`: `abs(NONE)` through direct printing and assignment, plus ordinary numeric inputs.

The expected values are represented directly by the output and inline comments in each fixture. These are regression fixtures; they do not replace the project's broader manual audit.
