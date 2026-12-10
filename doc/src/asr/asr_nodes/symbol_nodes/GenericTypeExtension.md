# GenericTypeExtension

A conditional extension or conditional conformance (`implements ... :: T{U} with ...`)
of a generic derived type, owned by the type's `Template` package.

## Declaration

### Syntax

```text
GenericTypeExtension(symbol_table symtab, identifier name,
    generic_extension_binding* bindings)
```

`symtab` is a child of the enclosing generic type package's symbol table. It
holds shadowed type-parameter variables for the generic type's parameters, the
combined `TraitConstraint` nodes (base constraints plus the `with` clause
constraints), the procedures bound exclusively by this conditional extension,
and any conditional `TraitImplementation` nodes.

`bindings` holds the conditional type-bound procedure bindings
([generic_extension_binding](../helper_nodes/generic_extension_binding.md))
declared by an inherent `implements :: T{U} with ...` block.

When the generic derived type is instantiated with concrete type arguments,
the extension is activated only if every `TraitConstraint` in `symtab` is
satisfied by those arguments; otherwise its procedures, bindings, and
conformances are omitted from the instance.

See [generic_extension_binding](../helper_nodes/generic_extension_binding.md),
[struct_generic](../helper_nodes/struct_generic.md), and the
[traits guide](../../traits.md).
