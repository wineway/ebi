# 12 Ebi syntax extensions

[Specification](README.md) · [Previous — LLVM AOT and interoperability](11-runtime-interop.md) · [Implementation status](../docs/status.md)

These grammar fragments collect the forms already used in `approved-plan.md`, lines 56–106, 212–405, 450–569, 622–683, 828–944, and 1285–1304. Ordinary Erlang modules, clauses, patterns, guards, exceptions, and expressions retain their existing syntax. The productions below cover syntax Ebi adds or assigns a static meaning to. They imply no additional forms for features whose syntax remains undecided.

## Notation and checking order

Double quotes mark source tokens. The symbol `|` separates alternatives, parentheses group them, `*` means zero or more occurrences, and `?` marks an optional item. `List1(X)` denotes a nonempty comma-separated list in square brackets. The symbols `Atom`, `Var`, `NatLiteral`, `Type`, `Expr`, and `ExprSeq` denote an atom, a variable name, a nonnegative integer literal, a type, an expression, and a nonempty comma-separated expression sequence, respectively. The `Type` production can include the Ebi type applications below.

```ebnf
List1(X)    ::= "[" X ("," X)* "]"
NameArity   ::= Atom "/" NatLiteral
Targets     ::= NameArity | List1(NameArity)
```

1. Determine the syntactic position first. Parse calls to function values in ordinary expressions, type applications, and explicit allocations according to their respective forms.
2. Collect all module declarations, then bind by name and arity. Preserve shorthand forms, qualified names, and the source location of each declaration.
3. Use the target declaration to check kinds, value indices, permissions, and properties. Verify the referenced definitions, implementations, and exports. Runtime evaluation order still follows [Modules and evaluation](01-syntax.md).
4. Once the public signatures and evidence are settled, verify that the LLVM target honors the declarations when generating native artifacts. Successful parsing alone establishes no target capability.

## Exports and function requirements

```ebnf
CheckedExport ::= "-export_ebi" "(" List1(NameArity) ")" "."
Check         ::= "-check" "(" "{" Targets "," List1(Requirement) "}" ")" "."
Requirement   ::= "pure" | "total" | "native" | "zero_alloc" | "no_alloc" | "no_gc"
                | "in_place" | "no_copy"
LegacyCheck   ::= LegacyName "(" List1(NameArity) ")" "."
LegacyName    ::= "-total" | "-native" | "-zero_alloc" | "-no_alloc" | "-no_gc"
Proof         ::= "-proof" "(" List1(NameArity) ")" "."
```

The single attribute value of `-check` is a two-element tuple. A list of targets must be nonempty. The property list must always be nonempty. For other attributes, this section shows only the nonempty forms used in the original draft. Each example below assumes compatible definitions for its targets.

| Form | Check result |
|---|---|
| `-check({main/0, [pure]}).` | Valid form. Zero-arity functions are allowed |
| `-check({[linear/2, norm/1], [native, no_alloc]}).` | Both functions have two explicit requirements. Also check `zero_alloc` for each |
| `-check(linear/2, [native]).` | Reject because the attribute has two arguments |
| `-check({[], [pure]}).` or `-check({norm/1, []}).` | Reject an empty target or property list |
| `-check({norm/1, [proof]}).` | Unknown property. Proof functions use `-proof` |
| The same `f/1` appears in both `-export` and `-export_ebi` | Each declaration parses separately. Reject the combination when merging visibility |

Merge requirements from different declarations for the same target. The `-proof` attribute conflicts with `total` and `native`. See [Functions and effects](07-functions-effects.md), [Checked exports](11-runtime-interop.md), and acceptance cases A06–A09.

<a id="updates"></a>

## Version statements and conditional matching

```ebnf
FunctionBody ::= ((Expr | Version) ",")* Expr
Version      ::= Var ":=" Expr
MaybeExpr    ::= "maybe" ((MaybeItem | Version | Bind | FieldBind) ",")* MaybeItem "end"
MaybeItem    ::= Expr | Pattern "?=" Expr
Bind         ::= Pattern "<-" Expr
FieldBind    ::= Var ":=" Var "#" Atom "{" Atom "<-" Expr "}"
```

`MaybeExpr` is an expression. Parse `Pattern` as an ordinary pattern. A `Version` can appear only in the nonfinal positions shown above. The two variables in `FieldBind` must name the same binding. `Bind` and `FieldBind` require a [Monad context](02-types.md#conditional-match), in which a final `?=` is also invalid. `?=` is a single token valid only at the top level of the current block. The separate use of `<-` in a list comprehension is unchanged. The forms `?MODULE` and `?LINE` still parse as macros. The word `maybe` introduces a block only when the tokens can form one. Atoms, quoted names, and ordinary and qualified calls keep their existing meanings. When the opening tokens also fit an ordinary call or infix expression, prefer the existing interpretation if it completes the enclosing construct. Parenthesized expressions, operations following a unary operator, and subsequent items can all belong to the block. Leave any `end` required by the enclosing construct available to close it. Match nested blocks independently, as in `maybe (N), X = maybe (N) end, X end`. Write `'maybe'(N)` to require an ordinary call. The word `set` remains an ordinary name. Map types, patterns, and updates retain their uses of `:=`. For bindings, scope, and results, see [Chapter 1](01-syntax.md#versions).

## Type applications and resource modes

```ebnf
CellType       ::= "ebi_heap" ":" "cell" "(" Type ")"
ConstructorApp ::= Var "(" Type ")"
ExplicitApp    ::= "ebi" ":" "app" "(" Head "," Argument ("," Argument)* ")"
Head           ::= Atom | Var
Argument       ::= Type | Index
TupleMap       ::= "ebi" ":" "tuple_map" "(" Head "," Var ")"
ModeUse        ::= ("ebi" ":")? Mode "(" Type ")"
Mode           ::= "borrow" | "borrow_mut" | "unique" | "local" | "once"
```

`Index` denotes a value index permitted by the target signature, such as `N`, `0`, or `ebi:app(plus, N, 0)`. A type argument and a value index can have the same spelling. The `ConstructorApp` production shows the V1.4 unary constructor form. The `TupleMap` production shows the form with a variable for a sequence of field types. A `ModeUse` acquires its mode semantics only after it binds to the corresponding built-in declaration.

| Position | Interpretation |
|---|---|
| `M(A)` and `ebi:app(M, A)` in a type | For a unary constructor parameter, both forms produce the same application. See [Generics](03-generics.md) |
| `ebi:unpredictable(Condition)` in an expression | A qualified call to the [Boolean decision marker](10-library.md#unpredictable). It has one expression argument and introduces no keyword or pattern form |
| `M(A)` in an expression | Calls a function value. Account for its actual evaluation and effects |
| `option(T)` and `ebi:app(option, T)` | The first looks up a type. The second gives priority to a function of the same name and arity. If that function exists and fails checking, report the error immediately |
| `ebi:app(payload, K)` | Interpret `K` as a value index according to the declaration of `payload/1`. See [Dependent types](08-dependent-types.md) |
| Parameter `buffer()`, result `buffer()` | Once resolved to the built-in buffer, the parameter gives a read-only borrow and the result requires a verifiable independent owner. The parameter spelling alone grants no permission to return ownership of that resource to the caller |
| Parameter `borrow_mut(buffer())` or `unique(buffer())` | Permits exclusive writes or ownership transfer, respectively. The mode `once(F)` constrains only the number of calls. Check callback parameters separately from enclosing function parameters |

The default modules for `buffer/0` and `buffer/1` differ. A local type with the same name and arity takes precedence. See the complete [shorthand binding rules](01-syntax.md). Permission inference and the resolved types together determine the [ownership contract](05-ownership.md). The public syntax for permission polymorphism in V2 remains open. The `Var` production above does not automatically introduce a permission variable.

## Generic interfaces, specialization, and derivation

```ebnf
UnaryKind     ::= "-kind" Var "::" "type" "(" ")" "->" "type" "(" ")" "."
UnaryImpl     ::= "-behaviour" "(" Atom "," "[" NameArity "]" ")" "."
Specialize    ::= "-specialize" "(" NameArity "," List1(Instance) ")" "."
Instance      ::= Binding | List1(Binding)
Binding       ::= "{" Var "," (Type | NatLiteral) "}"
Derive        ::= "-derive" "(" Atom "," List1(Operation) ")" "."
Operation     ::= "encode" | "decode" | "compare"
```

- The declaration `-kind M :: type() -> type().` appears in the interface module, and `-behaviour(monad, [option/1]).` appears in the implementing module. Use constructor applications in type positions in `-callback` and `-spec`. The constraint `when M :: monad()` restricts the choice of implementation. The existing `-behaviour(Name).` form remains compatible.
- The declaration `-specialize(id/1, [{A, integer()}, {A, binary()}]).` specifies two instances. In `-specialize(pair/2, [[{A, integer()}, {B, atom()}]]).`, the signature is assumed to have parameters `A` and `B`. The inner list fully specifies one instance. Check bindings against variable identities in the signature. Specialization on constant indices becomes available in V2.2.
- The declaration `-derive(user, [encode, decode, compare]).` targets a named type. Generated functions undergo the ordinary signature, conflict, export, and resource checks.
- The form `ebi:tuple_map` appears in types. The calls `ebi:tuple_all/1` and `ebi:tuple_sequence/1` are value operations that resolve to the corresponding built-in declarations. Expansion preserves fixed arity. See [Instances and tuple expansion](03-generics.md) and acceptance cases B01–B15.

## Layout and explicit allocation

```ebnf
Layout        ::= "-layout" "(" LayoutTarget "," LayoutMode ")" "."
LayoutTarget  ::= Atom | NameArity
LayoutMode    ::= "native" | "c" | "packed" | "transparent"
                | "{" "align" "," NatLiteral "}"
EnableArena   ::= "-ebi" "(" "[" "arena" "]" ")" "."
StackExpr     ::= "stack" ":" "hint" "(" AllocationSite ")"
HeapExpr      ::= "heap" ":" ("new" | "alloc" | "zalloc") "(" Expr ")"
ArenaAlloc    ::= "arena" ":" ("alloc" | "zalloc") "(" Expr "," Expr ")"
ArenaExpr     ::= "arena" Expr "of" Var "->" ExprSeq "end"
```

An atom in `LayoutTarget` selects a record or an unambiguous zero-arity type. Use `name/0` to select a zero-arity type explicitly. The `align` option requires a power of two supported by the target. In `ebi:sizeof(T)`, `ebi:alignof(T)`, and `ebi:offsetof(T, Field)`, interpret `T` as a type. See [Layouts and observable behavior](04-numbers-layout.md).

`AllocationSite` identifies the outermost construction site allowed by the [region specification](06-regions.md) and supported by the current target. Only `ArenaExpr` requires `EnableArena`. Identify the other built-in forms by their qualified module, name, and arity. For `gc:hint/1` and the restrictions on local byte literals, see [read-only GC bytes](06-regions.md#gc-bytes).

| Input | Interpretation |
|---|---|
| `stack({X,Y})`, `arena(N)` | Ordinary function calls. They retain that meaning even with the extension enabled |
| `stack:hint({X,Y})` | Specifies the tuple allocation site. Check the layout, origin, and region |
| `stack:hint(X)` | Reject because a variable provides no new allocation site |
| `arena 64 of A -> ebi_mem:alloc(A, 8) end` | The form is valid. Escape checking rejects it because the success result would carry a sub-buffer out of the region |
| `stack 64 of B -> ... end` | Proposed syntax outside V1 |

Constructing a `local(T)` result directly in the caller’s region requires no new `return` syntax. Modules that use only `ebi_mem:alloc/1`, default destruction, and early release can also leave explicit allocation syntax disabled. See acceptance cases D01–D22.
