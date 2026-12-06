# K0 language reference

## 1. Lexical rules

- A statement ends at the newline. There are no semicolons.
- An expression can continue on the next line only inside `()`, `[]`, or a struct literal `{}`.
- A comment starts with `//` and ends at the newline.
- Keywords: `fn st en let mut if el lp rt bk ct in true false none map`.
- The primitive type names `i8 i16 i32 i64 u8 u16 u32 u64 f32 f64 str` are reserved. `b` and `v` are type names only in a type position, so you can use them as variable names.
- Integer literals: `42`, `1_000_000`, `0xff`. Float literals: `1.5`, `1e9`, `2.5e-3`. Character literals: `'a'` (type `u8`).
- String escapes: `\n \t \r \0 \\ \" \' \xHH`.

## 2. Types

| Type | Meaning | C type |
| --- | --- | --- |
| `i8 i16 i32 i64` | signed integers | `int8_t` … `int64_t` |
| `u8 u16 u32 u64` | unsigned integers | `uint8_t` … `uint64_t` |
| `f32 f64` | floats | `float`, `double` |
| `b` | boolean | `bool` |
| `str` | immutable byte string `{ptr, len}` | `K0_Str` |
| `v` | no value | `void` |
| `[]T` | slice `{ptr, len, cap}`, bounds-checked | `K0_Slice_T` |
| `?T` | optional | `K0_Opt_T` |
| `!T` | result: a `T` or an error string | `K0_Res_T` |
| `map<K,V>` | hash map with insertion order | `K0_Map*` |
| `st` name | struct, a value type | `struct` |
| `en` name | enum | `int32_t` |

Map keys can be integers, `b`, `str`, or enums.

There are no implicit casts. A cast is a call of the type name: `f64(n)`, `i32(x)`, `str(n)`.

- Integer to integer: the value wraps.
- Float-to-integer casts truncate toward zero. NaN, infinity, and truncated values outside the target range trap with `cast_range`.
- `str(x)` accepts integers, floats, `b`, enums (gives the variant name), and `[]u8`.

A literal takes the type that the context expects. `let x u8 = 5` makes a `u8`. `x * 2` uses the type of `x`. Without context, an integer literal is `i64` and a float literal is `f64`. An integer literal can become a float (`let f f64 = 2`).

## 3. Declarations

```k0
st Point {
  x i64
  y i64
}
st Pair { a i32, b i32 }        // commas are also permitted

en Color { Red, Green, Blue }

fn area(w i64, h i64) i64 {
  rt w * h
}
fn fill(mut xs []i64, v i64) {   // `mut` lets the function assign through the parameter
  lp i in 0..xs.len { xs[i] = v }
}
```

- Declarations can be in any sequence. A function can call a function that is declared later.
- The entry point is `fn main()`, `fn main() !v`, or `fn main() i32`.
- When `main` returns `err`, the program prints `{"error":"..."}` on stderr and exits with code 1.
- A function with the return type `!v` returns `ok()` automatically at its end.
- A struct cannot contain itself by value. Use `[]T` for recursive data.
- There are no global variables.

## 4. Statements

```k0
let x = 1                 // immutable
mut y i32 = 2             // mutable, with a type annotation
y = y + 1                 // assignment
p.x = 5                   // field assignment (the variable must be `mut`)
xs[0] = 9                 // element assignment (the variable must be `mut`)

if a < b {
  ...
} el if a == b {
  ...
} el {
  ...
}

lp { ... }                // infinite loop
lp i < n { ... }          // loop while the condition is true
lp i in 0..n { ... }      // range, the end is exclusive
lp x in xs { ... }        // each element of a slice, each byte of a str, each key of a map
lp i, x in xs { ... }     // index and element
lp k, val in m { ... }    // key and value of a map

rt value                  // return
bk                        // break
ct                        // continue

@arena { ... }            // scoped arena, see section 8
```

Rules:

- Each variable must have an initial value.
- A name can be declared only once in a function. Shadowing is an error (`E006`). A function cannot have the name of a builtin.
- There are no compound assignments. Write `x = x + 1`. `x += 1` gives `E027` with the fix.
- A result (`!T`) cannot be discarded. Use `?`, or assign it.

## 5. Expressions and the operator rule

Operators are in three tiers:

| Tier | Operators |
| --- | --- |
| logical | `&&` `\|\|` |
| comparison | `==` `!=` `<` `<=` `>` `>=` |
| arithmetic | `+` `-` `*` `/` `%` `&` `\|` `^` `<<` `>>` |

- You can mix tiers without parentheses: `a + b < c && d == e`.
- You can chain one operator: `a + b + c`, `p && q && r`.
- Two different operators of one tier need parentheses: `a + (b * c)`, `(p && q) || r`.
- Comparisons do not chain: `a < b < c` is an error.
- Unary operators: `-x`, `!flag`, `~bits`.

The compiler reports `E014` with the fully parenthesized `fix`.

Both operands of a binary operator must have the same type. Add a cast if they are different.

**Evaluation order** is always left to right. Operands, call arguments, and struct fields are evaluated in source sequence. `&&` and `||` evaluate the right operand only when it is necessary.

**Integer semantics:** overflow wraps. Division or remainder by zero traps. A shift count that is not less than the bit width traps. Float arithmetic follows IEEE 754 (division by zero gives `inf`).

`+` joins two `str` values. `==`, `!=`, `<`, `<=`, `>`, `>=` compare `str` values by bytes.

## 6. Structs and enums

```k0
let p = Point{x: 1, y: 2}     // all fields are necessary
let c = Color.Green
if c == Color.Red { ... }
print(c)                      // prints "Green"
let n = i32(c)                // 1
```

Structs are values. An assignment makes a copy.

## 7. Slices, strings, and maps

```k0
mut xs = [1, 2, 3]            // slice literal
mut ys = []f64()              // empty slice
mut zs = []i64(10)            // 10 elements, all zero
push(xs, 4)                   // append (the variable must be `mut`)
let last = pop(xs)            // remove the last element, traps if empty
let n = xs.len
let part = xs[1..3]           // sub-slice, shares storage. Also xs[..2] and xs[1..]
sort(xs)                      // ascending, with floating-point NaNs last

let s = "hello"
let c = s[0]                  // u8
let t = s[1..3]               // "el"
let u = s + " " + str(42)

mut m = map<str,i64>()
m["a"] = 1                    // insert or update
let a = m["a"]                // traps if the key is missing
let g = get(m, "zz")          // ?i64
if has(m, "a") { del(m, "a") }
let ks = keys(m)              // []str in insertion order
```

Slices and maps are references. A copy of a slice shares the elements. After `push`, a copy can share the storage or not. Do not rely on a second copy after you `push`. Return the new slice from a function instead.

## 8. Memory: arenas

There is no `free` and no borrow checker. All allocations come from the active arena.

- `main` creates the root arena. The arena is released when the program ends.
- A function allocates from the arena of its caller. Thus a function can return slices and strings.
- `@arena { ... }` creates a new arena. The arena is released when the block ends (also on `rt`, `bk`, `ct`, and `?`).

Use `@arena` in a loop to release temporary memory in each iteration:

```k0
lp i in 0..n {
  @arena {
    let tmp = build_table(i)      // released at the end of the block
    total = total + score(tmp)    // an integer can leave the block
  }
}
```

Data from an `@arena` block must not stay reachable after the block. The compiler enforces this with these rules. A value is *pointerful* if it contains a `str`, a slice, or a map. An *outer* variable is a variable that was declared before the block.

1. You cannot assign a pointerful value to an outer variable (or to its fields or elements).
2. You cannot `push` to an outer slice, and you cannot insert into an outer map.
3. You cannot `rt` a pointerful value from inside the block.
4. You cannot pass or copy an outer value if a function could store pointerful data through it (a map, or a slice whose elements are pointerful). You can read it: index it, take `.len`, loop over it, or give it to a builtin.

A violation is `E020 arena_escape`. To get a result out of the block, use numbers, booleans, or enums.

## 9. Optionals and results

```k0
fn index_of(xs []i64, x i64) ?i64 {
  lp i, v in xs {
    if v == x { rt some(i) }
  }
  rt none
}

fn parse(s str) !i64 {
  let n = atoi(s)?            // on err: return the err from this function
  if n < 0 { rt err("negative") }
  rt ok(n)
}
```

| Form | Meaning |
| --- | --- |
| `some(x)`, `none` | make a `?T` |
| `ok(x)`, `ok()`, `err("text")` | make a `!T`. `err` accepts a string literal or `r.err` |
| `x.ok` | `b`: the value is present |
| `x.val` | the value. Traps (`unwrap_none`, `unwrap_err`) if it is absent |
| `r.err` | the error string of a `!T` (`""` if ok) |
| `or(x, d)` | the value, or `d` if it is absent |
| `x?` | the value, or return early. `!T` needs a function that returns `!U`. `?T` needs `?U` |

`none`, `ok`, and `err` get their type from the context: a return type, a type annotation, a parameter, or a field.

## 10. Builtin functions

| Function | Type | Notes |
| --- | --- | --- |
| `print(a, b, ...)` | `v` | Values with spaces between them, then a newline. Accepts numbers, `b`, `str`, enums |
| `write(a, b, ...)` | `v` | No spaces, no newline |
| `eprint(a, b, ...)` | `v` | As `print`, to stderr |
| `push(xs, x)` / `pop(xs)` | `v` / `T` | |
| `sort(xs)` | `v` | `[]T` of numbers or `str` |
| `has(m, k)` / `get(m, k)` / `del(m, k)` / `keys(m)` | `b` / `?V` / `v` / `[]K` | |
| `min(a, b)` / `max(a, b)` / `abs(a)` | number | |
| `sqrt floor ceil round exp log sin cos tan` | `f64 -> f64` | |
| `pow(a, b)` / `atan2(a, b)` | `f64` | |
| `atoi(s)` / `atof(s)` | `!i64` / `!f64` | Errors: `bad_int`, `int_range`, `bad_float` |
| `find(s, sub)` | `i64` | Index of the first match, or `-1` |
| `split(s, sep)` / `join(xs, sep)` / `trim(s)` | `[]str` / `str` / `str` | An empty `sep` splits into bytes |
| `bytes(s)` | `[]u8` | A copy. `str(bs)` converts back |
| `readln()` | `?str` | One line from stdin. `none` at the end of input |
| `read_file(path)` / `write_file(path, s)` | `!str` / `!v` | Errors: `io_open`, `io_read`, `io_write` |
| `args()` | `[]str` | The command-line arguments |
| `exit(code)` | `v` | `code` is `i32` |
| `assert(cond)` / `panic(msg)` | `v` | Traps |

The length is a field: `xs.len`, `s.len`, `m.len` (type `i64`).

## 11. Typed holes

`??` is valid where an expression is valid. The compiler reports `H001` with the expected type and the variables in scope. A file with holes does not compile to C, but all other code is checked.

## 12. What K0 does not have

Macros, user generics, methods, inheritance, exceptions, null, pointers, global variables, closures, modules, `match`, and operator overloading.

## 13. Grammar (LL(1))

```
program  = { decl NL }
decl     = "st" ID "{" { ID type } "}"
         | "en" ID "{" { ID } "}"
         | "fn" ID "(" [ param { "," param } ] ")" [ type ] block
param    = [ "mut" ] ID type
type     = "[" "]" type | "?" type | "!" type | "map" "<" type "," type ">" | ID
block    = "{" { stmt NL } "}"
stmt     = ( "let" | "mut" ) ID [ type ] "=" expr
         | "if" expr block { "el" "if" expr block } [ "el" block ]
         | "lp" block
         | "lp" expr block
         | "lp" ID [ "," ID ] "in" expr [ ".." expr ] block
         | "rt" [ expr ] | "bk" | "ct"
         | "@" "arena" block
         | expr [ "=" expr ]
expr     = unary { binop unary }
unary    = ( "-" | "!" | "~" ) unary | postfix
postfix  = primary { "[" expr "]" | "[" [ expr ] ".." [ expr ] "]" | "." ID | "?" }
primary  = INT | FLOAT | STRING | CHAR | "true" | "false" | "none" | "??"
         | "(" expr ")"
         | "[" [ expr { "," expr } ] "]"
         | "[" "]" type "(" [ expr ] ")"
         | "map" "<" type "," type ">" "(" ")"
         | ID
         | ID "(" [ expr { "," expr } ] ")"
         | ID "{" [ ID ":" expr { "," ID ":" expr } ] "}"      (ID is a struct name)
```

The two `lp` forms that start with `ID` are left-factored: the parser decides after the identifier.
`ID {` is a struct literal only when `ID` is the name of a struct. The compiler indexes all struct names before it parses.
