# K0

K0 is a statically typed language for LLM coding loops. The compiler lowers K0 to C99.
The compiler is one C file. The runtime is one C header.

```k0
st Stats {
  min f64
  max f64
  avg f64
}

fn calc(xs []f64) !Stats {
  if xs.len == 0 { rt err("empty") }
  mut lo = xs[0]
  mut hi = xs[0]
  mut sum = 0.0
  lp x in xs {
    if x < lo { lo = x }
    if x > hi { hi = x }
    sum = sum + x
  }
  rt ok(Stats{min: lo, max: hi, avg: sum / f64(xs.len)})
}

fn main() !v {
  let s = calc([3.5, 1.0, 4.25, 9.0])?
  print("min", s.min, "max", s.max, "avg", s.avg)
}
```

## Build

```sh
make          # builds build/k0 (needs a C99 compiler and xxd)
make test     # runs the test suite
make install  # copies build/k0 to /usr/local/bin
```

## Use

| Command | Function |
| --- | --- |
| `k0 run file.k0 [args...]` | Compiles and runs the program. |
| `k0 build [--release] [-o out] file.k0` | Makes a native binary. `--release` uses `-O3 -flto`. |
| `k0 check file.k0` | Prints diagnostics only. This is the fastest loop (about 3 ms). |
| `k0 emit file.k0` | Prints the lowered C99. |
| `k0 rt` | Prints `k0_rt.h`. |

`k0 run` uses `tcc` when `tcc` is in the `PATH`. If not, it uses `cc -O0`.
Set `K0_CC` to select a different C compiler.

Exit codes: `0` success, `1` compile error (or `main` returned `err`), `2` usage or file error,
`3` runtime trap. `k0 run` returns the exit code of the program.

## Nightwatch

Draw a looping pixel-art coast at dusk, with a rotating lighthouse beam, a rocking sailboat, and moonlight on the water. The [Nightwatch example](examples/nightwatch.k0) draws all 64 frames and writes an animated GIF using its own palette, scanline rasterizer, and LZW encoder.

```sh
make
build/k0 run examples/nightwatch.k0 build/nightwatch.gif
```

Open `build/nightwatch.gif` in a browser to watch the loop.

## The agent loop

All diagnostics are single-line JSON on stderr. Most diagnostics contain a `fix` that you can apply directly.

```json
{"code":"E014","line":4,"col":11,"msg":"mixed_ops","got":"sum + x * 2","fix":"sum + (x * 2)"}
{"code":"E005","line":9,"col":15,"msg":"type_mismatch","expected":"i32","got":"f64","fix":"i32(b)"}
{"code":"E028","line":10,"col":3,"msg":"foreign_keyword","got":"return","fix":"rt"}
```

Write `??` where you do not know the expression. The compiler checks the remaining code and reports the type that the hole must have.

```json
{"code":"H001","line":9,"col":40,"expected":"i64","in_scope":["a:Account","cents:i64"]}
```

A runtime trap is also single-line JSON, with a call stack of K0 line numbers.

```json
{"trap":"index_oob","line":2,"msg":"index 2, len 2","stack":[{"fn":"third","line":2},{"fn":"outer","line":6},{"fn":"main","line":10}]}
```

## Documentation

- [docs/language.md](docs/language.md): the language reference.
- [docs/diagnostics.md](docs/diagnostics.md): all diagnostic codes and traps.
- [docs/internals.md](docs/internals.md): the compiler pipeline, the C mapping, and the runtime.
- [examples/](examples/): small programs.

## Differences from the design brief

- **Operator rule.** Operators are in three tiers: logical, comparison, arithmetic. You can mix tiers (`a + b < c && d`). You cannot mix two different operators of one tier (`a + b * c`). The brief made all mixes an error.
- **Compile speed.** With `cc -O0`, `k0 run` takes about 90 ms on macOS. `k0 check` takes about 3 ms.
- **Passes.** The compiler builds an AST for the file, then does one walk that checks types and emits C.
- **Runtime size.** `k0_rt.h` has about 530 lines, because it contains the map, the string functions, and the checked integer operations.
- **Errors.** `err(...)` accepts a string literal or the `.err` field of another result. This keeps the error text valid after an arena is released.
- **Scope.** A program is one file. There are no modules. `print` does not accept structs, slices, or maps.
- **Token cost.** The 40–55% token claim from the brief is not measured.
