# K0 internals

## Files

| File | Content |
| --- | --- |
| `src/k0.c` | The compiler: lexer, parser, checker, emitter, driver |
| `src/k0_rt.h` | The runtime header. `make` embeds it in the compiler binary (`build/k0_rt_embed.h`) |
| `tests/run.sh` | The test runner. `tests/ok` compares stdout, `tests/err` compares diagnostics, `tests/trap` compares trap output |

## Pipeline

1. **Lex.** The lexer makes all tokens, including newline tokens.
2. **Index type names.** A scan finds each `st NAME` and `en NAME`. The parser needs the struct names to recognize a struct literal (`Name {`) with one token of lookahead.
3. **Filter newlines.** A bracket stack removes the newline tokens inside `()`, `[]`, and struct literals.
4. **Parse.** A recursive-descent parser builds an AST. A syntax error stops the current top-level declaration only (`setjmp`/`longjmp`), and the parser continues at the next declaration.
5. **Check and emit.** One walk for each function checks the types and writes C at the same time. There is no IR.
6. **Assemble.** The output sections are joined: forward declarations, slice definitions, struct/optional/result definitions, inline helpers, prototypes, function bodies, C `main`.

`k0 run` and `k0 build` write `main.c` and `k0_rt.h` to a temporary directory and start the C compiler.
The flags are `-std=c99 -fwrapv -w` plus `-O0`, or `-O3 -flto` for `--release`.

## Type checking

- Types are interned. Two equal types are the same pointer.
- Each expression is checked with an optional *expected type*. The expected type gives literals, `none`, `ok`, `err`, and `[]` their type, and it is the `expected` value of a hole.
- When one operand of a binary operator is a literal, the other operand is checked first. Thus `1 + x` takes the type of `x`.
- An error produces the poison type. Operations on the poison type report nothing, so one mistake gives one diagnostic.

## The mixed-operator check

The parser uses normal precedence climbing so that it can build the `fix`. Then it walks each expression tree that has no parentheses. A binary node whose child is a different operator of the same tier is an `E014`. The `fix` text is the source text with parentheses added around those children.

## Evaluation order and hoisting

K0 evaluates operands, arguments, and struct fields from left to right. Before emission, `scan()` checks whether a call could change a sibling's value or whether two siblings could trap. For these expressions and those containing `?`, the emitter saves reads, calls, and checked operations in source order. It keeps short-circuited work inside the appropriate branch.

```k0
let a = say("a", 1) + say("b", 2)
```
```c
int64_t _t1 = K0_CALL(k0_user_say(_a, _d + 1, K0_STR("a"), 1LL));
int64_t _t2 = K0_CALL(k0_user_say(_a, _d + 1, K0_STR("b"), 2LL));
int64_t _t3 = _t1 + _t2;
int64_t k0_local_a = _t3;
```

For an indexed assignment, bounds and key checks precede any observable work on the right. A map assignment saves the map and key when needed. It resolves the entry at the store because a call on the right can grow the map and move its entries.

## C mapping

```c
static K0_Res_User_Stats k0_user_calc(K0_Arena* _a, int _d, K0_Slice_f64 k0_local_xs) { K0_ENTER("calc");
  if (k0_local_xs.len == 0LL) { return K0_ERR(User_Stats, "empty"); }
  double k0_local_lo = K0_IDX(k0_local_xs, 0LL);
  ...
}
```

- **Line mirror.** Each K0 statement is emitted on the C line with the same number (a `#line` directive sets the start). Thus `__LINE__` in a runtime macro is the K0 line, and C compiler messages point at K0 lines.
- **Arena parameter.** Each function gets the active arena as `_a`. An `@arena` block declares `_a1`, `_a2`, … and releases them at each exit of the block.
- **Calls.** `K0_CALL(f(_a, _d + 1, x))` stores the current line in the shadow stack and passes the callee its depth. `K0_ENTER` records the function name in that frame. There is no work on return.
- **Names.** Generated C keeps source names visible with distinct prefixes for top-level declarations, locals, fields, and enum constants. Enum constants encode the enum name's length so that underscores in source names are unambiguous. Generated collection and wrapper types use a separate type encoding.
- **Small integers.** Arithmetic on `i8 i16 u8 u16` is cast back to the type after each operation, because C promotes to `int`.
- **Types.** Each `[]T`, `?T`, and `!T` that the program uses becomes a `K0_SLICE_*`, `K0_OPT_*`, or `K0_RES_*` macro instantiation. `k0_rt.h` already declares the slices of all primitive types and `?str`, `!i64`, `!f64`, `!str`, `!v`.

## Runtime (`k0_rt.h`)

- **Arena:** a list of chunks with bump allocation. Chunk sizes start at 64 KB and double up to 64 MB. All memory is zeroed.
- **Slices:** `{ptr, len, cap}`. `push` allocates a buffer of twice the size from the active arena when `len == cap`. A sub-slice gets `cap == len`, so a `push` to it always copies.
- **Maps:** an entry array in insertion order plus an open-addressing index table. Keys and values are stored as raw bytes. The hash is FNV-1a. A delete marks the entry, and the next growth removes it.
- **Checked operations:** `K0_DIV`, `K0_MOD`, `K0_SHL`, `K0_SHR`, `K0_F2I` call inline functions for each integer type.
- **Traps:** `k0_trap` writes the JSON line with the shadow stack and calls `exit(3)`.

To compile emitted C by hand:

```sh
k0 emit prog.k0 > prog.c && k0 rt > k0_rt.h
cc -std=c99 -fwrapv -O2 prog.c -o prog -lm
```

`-fwrapv` is necessary on GCC and Clang. Without it, signed overflow in `i32` and `i64` is undefined in C.

## Known limits

- One source file for each program.
- The shadow stack has a fixed depth of 10000 frames. A function with very large locals can exhaust the C stack before that limit.
- `print` does not format structs, slices, maps, optionals, or results.
