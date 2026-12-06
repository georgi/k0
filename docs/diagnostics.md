# K0 diagnostics

## Format

Each diagnostic is one line of JSON on stderr.

```json
{"code":"E005","line":9,"col":15,"msg":"type_mismatch","expected":"i32","got":"f64","fix":"i32(b)"}
```

- `code`, `line`, `col`, and `msg` are always present. `line` and `col` start at 1.
- `fix`, when present, is replacement text. Replace the `got` text (or the expression at `line`:`col`) with it.
- The compiler reports a maximum of 20 diagnostics for each run.
- The compiler reports a maximum of one syntax error for each top-level declaration. Type errors are reported for all declarations that parse.
- The exit code is 1 if there is a diagnostic.

## Compile-time codes

| Code | `msg` | Cause | Other keys |
| --- | --- | --- | --- |
| E001 | `unexpected_char`, `bad_escape` | A character that is not part of K0 | `got` |
| E002 | `unterminated_string`, `unterminated_char` | A literal without the closing quote | |
| E003 | `syntax` | The parser expected a different token | `expected`, `got` |
| E004 | `undefined` | Unknown variable | `name`, `fix` (nearest name) |
| E005 | `type_mismatch` | The type is not the expected type | `expected`, `got`, `fix` (cast, `ok(...)`, `some(...)`, `x?`, `x.val`) |
| E006 | `redefined` | The name is already in use (no shadowing) | `name` |
| E007 | `arg_count` | Incorrect number of arguments | `expected`, `got` |
| E008 | `unknown_fn` | Unknown function. `len(x)` gets the fix `x.len` | `name`, `fix` |
| E009 | `unknown_field` | Unknown field or enum variant | `name`, `type`, `fix` |
| E010 | `immutable` | Assignment through a `let` variable or a parameter without `mut` | `name`, `fix` |
| E011 | `missing_return`, `missing_return_value` | A path has no `rt`, or `rt` has no value | `name`, `expected` |
| E012 | `bad_operand`, `not_printable`, `void_value` | The operator or builtin does not accept this type | `op`, `type` |
| E013 | `unknown_type`, `bad_type`, `bad_map_type` | Unknown or invalid type | `got`, `fix` |
| E014 | `mixed_ops` | Two different operators of one tier without parentheses | `got`, `fix` |
| E015 | `bad_try` | `?` on a value that is not `?T`/`!T`, or the function returns a different kind | `got`, `fn_returns` |
| E016 | `no_context` | `none`, `ok`, `err`, or `[]` without an expected type. Add a type annotation | `got` |
| E017 | `outside_loop` | `bk` or `ct` outside a loop | `got` |
| E019 | `recursive_struct` | A struct contains itself by value | `name` |
| E020 | `arena_escape` | Data from an `@arena` block would stay reachable after the block | `name` |
| E021 | `no_main`, `bad_main` | `main` is missing or has an incorrect signature | `fix`, `expected` |
| E022 | `bad_cast` | The cast is not defined | `from`, `to` |
| E023 | `missing_field`, `empty_decl` | A struct literal does not set all fields, or a declaration is empty | `name`, `type` |
| E024 | `uninitialized` | `let` or `mut` without `=` | `name` |
| E025 | `err_not_literal` | `err(...)` needs a string literal or `r.err` | `got` |
| E027 | `compound_assign` | `+=`, `-=`, `*=`, `/=`, `%=` do not exist | `got`, `fix` |
| E028 | `foreign_keyword` | A keyword from a different language (`return`, `else`, `while`, `func`, …) | `got`, `fix` |
| E029 | `unused_result` | A `!T` value is discarded | `got`, `fix` |
| E031 | `not_assignable` | The left side is not a variable, field, or element | `got` |
| E032 | `semicolon` | K0 has no semicolons | `got`, `fix` (empty: delete it) |
| E033 | `unused_value` | An expression statement that is not a call | `got` |
| E034 | `unexpected_return_value` | `rt value` in a function that returns `v` | `got` |
| E035 | `literal_range` | The integer literal does not fit the type | `type` |
| E900 | `c_backend` | The C compiler failed. This is a compiler bug or a missing C compiler | `cc`, `detail` |
| E000 | `cannot_read`, … | File or resource problem. Exit code 2 | |

## Typed holes

```json
{"code":"H001","line":10,"col":11,"expected":"f64","in_scope":["xs:[]f64","lo:f64","hi:f64"]}
```

`expected` is `"unknown"` when the context gives no type (for example `let x = ??`). `in_scope` shows each visible variable as `name:type`.

## Runtime traps

A trap prints one line of JSON on stderr and exits with code 3. Buffered stdout is written first.

```json
{"trap":"index_oob","line":2,"msg":"index 2, len 2","stack":[{"fn":"third","line":2},{"fn":"outer","line":6},{"fn":"main","line":10}]}
```

`stack` starts at the function that trapped. Each `line` is a K0 source line. The stack shows a maximum of 16 frames. `truncated` gives the number of frames that are not shown.

| `trap` | Cause |
| --- | --- |
| `index_oob` | Index outside a slice or string |
| `slice_oob` | Bad bounds in `a[i..j]` |
| `div_zero` | Integer division or remainder by zero |
| `shift_range` | Shift count is negative or not less than the bit width |
| `cast_range` | A float does not fit the integer type |
| `unwrap_none` / `unwrap_err` | `.val` on `none` or on an `err` |
| `key_missing` | `m[k]` with a key that is not in the map |
| `nil_map` | Insert into a map that was not created (a zero element of `[]map<..>(n)`) |
| `pop_empty` | `pop` on an empty slice |
| `bad_len` | `[]T(n)` with a negative or too large `n` |
| `assert` / `panic` | `assert(false)` or `panic(msg)` |
| `stack_overflow` | More than 10000 nested calls (`-DK0_MAX_DEPTH=n` changes the limit) |
| `oom` | Memory is not available |

When `main` returns an error, the output is `{"error":"text"}` and the exit code is 1.
