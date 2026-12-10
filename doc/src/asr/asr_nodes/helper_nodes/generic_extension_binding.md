# generic_extension_binding

A conditional type-bound procedure binding stored on a
[GenericTypeExtension](../symbol_nodes/GenericTypeExtension.md).

## Declaration

### Syntax

```text
generic_extension_binding = (identifier name, identifier? self_argument,
    identifier proc_name, symbol proc, abi abi, bool is_deferred,
    bool is_nopass, access access)
```

### Arguments

| Argument | Description |
| --- | --- |
| `name` | Binding name as called on an instance (`obj%name(...)`). |
| `self_argument` | Optional passed-object dummy argument name (`pass(self)`). |
| `proc_name` | Name of the bound procedure. |
| `proc` | Symbol of the bound procedure (in the extension's or package's symbol table). |
| `abi` | ABI of the binding. |
| `is_deferred` | Whether the binding is deferred (`false` for `implements` blocks). |
| `is_nopass` | Whether the binding has the `nopass` attribute. |
| `access` | Access specifier (`Public` or `Private`). |

When the owning [GenericTypeExtension](../symbol_nodes/GenericTypeExtension.md)
is activated for a concrete generic type instance, each
`generic_extension_binding` is materialized as a
[StructMethodDeclaration](../symbol_nodes/StructMethodDeclaration.md) in the
instance's symbol table.
