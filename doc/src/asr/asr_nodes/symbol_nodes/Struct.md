# Struct

A derived type definition.

## Declaration

### Syntax

```text
Struct(symbol_table symtab, identifier name, ttype struct_signature,
    identifier* dependencies, identifier* members,
    identifier* member_functions, abi abi, access access,
    bool is_packed, bool is_abstract, bool is_sequence,
    call_arg* initializers, expr? alignment, symbol? parent,
    identifier* kind_params, symbol? kind_template, bool is_sealed, symbol* trait_obligations,
    struct_generic? generic, identifier? qualified_name)
```

### Arguments

| Argument | Description |
|----------|-------------|
| `symtab` | the symbol table of the type: one [Variable](Variable.md) per data component and one [StructMethodDeclaration](StructMethodDeclaration.md) per type-bound procedure. |
| `name` | the name of the derived type. |
| `struct_signature` | the [StructType](../type_nodes/StructType.md) that describes an instance of this type, with `is_cstruct` true (`asr.verify.struct.signature_is_instance_type`). |
| `dependencies` | the names of the symbols the definition refers to. |
| `members` | the names of the data components, in declaration order. The order fixes the storage layout. |
| `member_functions` | the names of the type-bound procedures. |
| `abi` | `Source` for a type defined here, `BindC` for `bind(c)`. |
| `access` | `Public` or `Private`. |
| `is_packed` | `true` when the layout must not be padded. |
| `is_abstract` | `true` for an `abstract` type, which cannot be instantiated. |
| `is_sequence` | `true` for a `sequence` type, whose components are laid out in declaration order with no padding. |
| `initializers` | the default initializers of the components, in `members` order. |
| `alignment` | an explicit alignment in bytes, or `nil`. |
| `parent` | the type this one extends, or `nil`. |
| `kind_params` | the names of the kind type parameters of the type. |
| `kind_template` | for a specialization of a type with kind type parameters, the type it was made from (whose own `kind_template` is `nil`); `nil` otherwise. |
| `is_sealed` | `true` when this type cannot be extended; incompatible with `is_abstract`. |
| `trait_obligations` | canonical nominal traits adopted by this declaration, including inherited obligations; not storage parents. |
| `generic` | for the definition of a generic derived type, its parameters; for an instance of one, its definition and type arguments ([struct_generic](../helper_nodes/struct_generic.md)); `nil` for any other type. |
| `qualified_name` | the name with the letter case of its declaration, prefixed by the names of the scoping units (module, submodule, program, procedures) that contain the declaration, each followed by `::`, as in `ShapesMod::SquareBox`; an instance of a generic derived type appends its unqualified type arguments, `ShapesMod::Holder{integer(4)}`. `nil` for a type that the compiler made. It is what the `type_name` intrinsic returns. |

### Return values

None.

## Description

**Struct** is the definition of a derived type, and it is a symbol: it is
owned by a symbol table and referred to by name. The type of a *variable* of
that type is the separate [StructType](../type_nodes/StructType.md), which
holds the component types.

Concrete adopting types require complete `TraitImplementation` records for
every obligation. An abstract type can leave requirements unsatisfied, without
inventing deferred ordinary bindings. Its concrete descendants must complete
them using their effective ordinary type-bound procedures. Verification checks
that descendants retain the inherited obligations and that completion records
agree with those bindings. A sealed type cannot be another type's `parent`.

A generic derived type's definition belongs to its `Template` package and is
never lowered; each instance is an ordinary type of the module or program
that created it, with the definition's components and bindings for its
concrete type arguments.

`members` is authoritative for layout. The symbol table is a mapping and says
nothing about order, so a backend that walks components must walk `members` and
look each name up, never iterate the symbol table.

Kind type parameters are not represented in the types of entities: the
frontend makes a separate Struct for each combination of kind type parameter
values a type is used with, its specialization, whose `kind_params` are empty
and whose Variables of the kind type parameters have the values. Its
`kind_template` is the type it was made from, in the same symbol table, so
that SAME_TYPE_AS and EXTENDS_TYPE_OF, which do not consider kind type
parameters, can treat all the specializations of a type as one type.

A component is read with
[StructInstanceMember](../expression_nodes/StructInstanceMember.md) and a whole
value is built with
[StructConstructor](../expression_nodes/StructConstructor.md).

## Examples

An ASR text document that uses it:

```{literalinclude} ../../examples/struct.asr
:language: clojure
```

## See Also

[StructType](../type_nodes/StructType.md), [StructInstanceMember](../expression_nodes/StructInstanceMember.md), [StructConstructor](../expression_nodes/StructConstructor.md), [StructMethodDeclaration](StructMethodDeclaration.md), [Union](Union.md)
