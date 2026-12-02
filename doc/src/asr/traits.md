# Experimental traits

Traits are an experimental, nonstandard LFortran extension. The initial
implementation supports nominal constraints for concrete derived types and
finite type sets of intrinsic types on generic procedures. Existing requirements,
templates, and standard Fortran
type-bound procedures keep their existing meanings.

The questions raised while implementing the Traits-for-Fortran proposal, the
choices made for this prototype and the open questions for the proposal are
recorded in
[Traits proposal: decisions, ambiguities and open questions](traits-decisions.md).

The LLVM backend also supports borrowed scalar runtime views and bounded scalar
allocatable ownership, invariant allocatable dummy slots, and scalar allocatable
function results, persistent nonowning scalar pointer views, and concrete
`SELECT TYPE` inspection of those views.

## Declaring a contract

A named abstract interface describes messages. A message that acts on an
object of the implementing type declares that object, its receiver, as a
`type(itself)` dummy with the PASS attribute:

```fortran
abstract interface :: IValue
    function get_value(self) result(res)
        type(itself), intent(in), pass :: self
        integer :: res
    end function get_value
end interface IValue
```

An `implements` block associates the required messages with module procedures:

```fortran
type :: Box
    integer :: value
end type Box

implements IValue :: Box
    procedure, pass :: get_value => box_value
end implements Box
```

The implementation's ordinary Fortran passed object takes the receiver's
place:

```fortran
function box_value(self) result(res)
    class(Box), intent(in) :: self
    integer :: res
    res = self%value
end function box_value
```

Having a method with the right name and signature is not sufficient: the type
must explicitly implement the trait. Import the module containing an
implementation before using its conformance. An `ONLY` import of a type retains
the public conformance records exported for that type by the explicitly used
module. It does not make implementations in unrelated, unseen modules visible.

### Receivers

Explicit receivers were approved and implemented on 2026-10-14; this section,
the examples and the other receiver rules of this document describe the
implemented rules.

A receiver is declared, never inferred (TD-36 of the
[decisions record](traits-decisions.md)): a message has one exactly when one
of its dummies is a scalar, nonpointer, nonallocatable, non-VALUE
`type(itself)` dummy with a bare PASS attribute. That dummy may have any name
and any position. Two such dummies, PASS on another dummy or on a result, and
PASS(name) or NOPASS on a dummy are diagnosed; an OPTIONAL, VOLATILE,
ASYNCHRONOUS or coarray receiver is not implemented yet. A TARGET receiver, as
a further report declares with `type(itself), pass, target, intent(in) ::
self`, is supported: the receiver of each implementation must then also have it,
while an implementation may still add TARGET to its own receiver when the
message's receiver does not (`traits_runtime_target_receiver_01`,
`traits_target_receiver_01`). Elsewhere, PASS,
PASS(name) and NOPASS remain attributes of bindings and procedure pointer
components, and are diagnosed on other declarations. A message without a
receiver is receiverless.
Another `type(itself)` dummy, without PASS, is an ordinary argument of the
implementing type, not a second receiver; in a message it is not implemented
yet.

The receiver's INTENT has its ordinary Fortran meaning:

- `intent(in)`: the message only reads its receiver, so any object can be
  the receiver, including a named constant, the associate name of an
  expression or an `intent(in)` view.
- `intent(inout)`: the message may read and define its receiver, so the
  object must be definable.
- `intent(out)`: the object must be definable and becomes undefined on entry.
  The implementation finalizes it, deallocates its allocatable components and
  applies its default initialization once, before its body, as for any
  `intent(out)` passed object. The object keeps its address, its allocation
  and its dynamic type, and a trait view of it keeps the implementations
  selected when the view was formed. For an object of an extension of the
  implementing type, these are the finalization, deallocation and default
  initialization of its dynamic type, including the components that the
  extension adds.
- no INTENT: as for any dummy without INTENT, a call does not require a
  definable object, and nothing is reset on entry; the implementation may
  define the receiver only when the object is definable.

So one trait can declare a getter with an `intent(in)` receiver and a mutator
with an `intent(inout)` receiver. A read-only view can hold any implementing
value and call the getter; calling the mutator through it is diagnosed, under
the same rule that rejects an `intent(in)` actual argument of an
`intent(inout)` dummy. Whether a procedure is a function or a subroutine does
not decide whether it mutates its receiver, and there is no mutating keyword.

A message with a receiver is bound with PASS or PASS(name). The passed object
of the implementation may have another name and position than the receiver,
and its INTENT must be exactly the receiver's: `intent(in)`, `intent(inout)`,
`intent(out)`, or none for none. The other dummies correspond in order to the
message's other dummies. A receiverless message is bound with NOPASS, or with
a `static` binding; its implementation has no passed object, and a call
through a trait object still selects the implementation from that object's
witness. A NOPASS or `static` binding of a message with a receiver, and a PASS
binding of a receiverless message, are diagnosed. A call uses the dummy names
of the message as keywords; the receiver is the object before `%`, never an
actual argument. Messages with the same name in combined traits must agree on
whether they have a receiver and on its INTENT, while the names and positions
of their receivers may differ. Initializer and operator requirements have no
receiver. A PURE message, or an ELEMENTAL one that is not IMPURE, follows the
ordinary PURE rules: the receiver of a PURE function message is `intent(in)`
(F2018 C1583), the receiver of a PURE subroutine message declares its INTENT
(C1584), and a PURE procedure calls only PURE messages.

The receiver is the source dummy whose PASS attribute is recorded in its
`Variable` (`ASRUtils::trait_message_receiver`). It is unrelated to the
private dispatch-context argument that the compiler gives a receiverless
message in its internal signature (see "Compiler representation").

`traits_receiver_intent_01` to `_07` and their standard-Fortran oracles check
getters and mutators through direct calls, components, array elements,
views, owners, pointers and constrained type parameters (`_01`), receiver
names and positions, independent passed-object positions and keywords
(`_02`), `intent(out)` finalization, deallocation and default initialization
once (`_03`), receivers without INTENT (`_04`), PURE messages (`_05`), trait
inheritance, weakened views and combinations (`_06`), runtime generic
messages over a closed type set and an open protocol (`_07`) and
`intent(out)` receivers of objects of an extension of the implementing type
(`_09`).
`traits_receiver_intent_08` checks that `pass`, `nopass` and `itself` stay
ordinary names in standard Fortran. The separately compiled
`traits_receiver_intent_separate_01` and its native gate
`traits_runtime_separate_01.py --receivers` reach two independently compiled
providers from a consumer compiled against the trait alone, and
`continue_compilation_traits_receiver_01` and `_02` check the declaration,
binding and call diagnostics.

## User-defined initializer bindings

A derived type can register module functions as constructor overloads:

```fortran
type :: Box
    integer :: n
contains
    initial :: from_integer, from_real
end type
```

Each initializer must return a nonpointer, nonallocatable scalar of the exact
declared type. Its arguments are the constructor arguments; no passed-object
argument is inserted. Ordinary generic resolution handles overloaded calls,
keyword arguments and optional dummies. When no user initializer matches, the
ordinary structure constructor remains available under its usual accessibility
and component rules. The constructor interface has the type's accessibility,
even when its implementation functions are private, and follows the existing
type import/renaming mechanism.

The frontend lowers these bindings to the same `GenericProcedure` representation
as an ordinary generic interface sharing a derived type's name. Calls use the
original functions directly, not receiver adapters or new virtual slots, so
existing function-result ownership and finalization apply. AST printing retains
the `initial ::` syntax. `initial` remains usable as an ordinary identifier.

An `initial ::` binding in an `implements` statement for a type of the same
module overloads the type's constructor in the same way, whether the statement
precedes or follows the type definition. An initializer may have generic
parameters of its own (see "Generic initializers"); initializer bindings of
parameterized derived types remain separate work.

## Binding procedures without traits

An `implements` statement without a trait list binds initializers and
ordinary methods to a derived type of its unit, as the paper's
`implements :: MyType` does:

```fortran
type :: MyType
    private
    real :: a
end type MyType

implements :: MyType
    initial :: init_by_int, init_by_real
    procedure, pass :: output
end implements MyType
```

Its procedures become the type's own bindings through the same machinery as
the bindings of its definition: the initializers overload the constructor and
the methods are ordinary type-bound procedures, so calls, `CLASS(MyType)`
dispatch, overrides in extensions and module files are those of the type's
own bindings. The statement may precede or follow the type, and
a name the type already binds is diagnosed. It acknowledges no trait: a type
that has every procedure a trait requires still conforms to it only where an
`implements` statement or attribute names the trait. `pass`, named `pass`,
`nopass` and `public` bindings are supported. A `final` statement adds final
subroutines to the type, as in its definition (`bind_implements_final`), also
in a statement with traits and for a generic type, whose instances map them
like the final subroutines of its definition. A `generic` binding (a generic
name, operator, assignment or defined input/output) is a generic binding of
the type, as in its definition; for a generic type it is not implemented yet.
A deferred binding and an
abstract type are diagnosed; static and operator bindings, other binding
forms, intrinsic types, and types of other units are not
implemented yet in a statement without traits. `traits_implements_bindings_01`
checks the bindings at run time, `traits_implements_final_01` and
`traits_implements_generic_01` the `final` and `generic` bindings, and
`continue_compilation_traits_binding_completion` the diagnostics.

## Initializer and operator requirements

A trait can require an initializer and intrinsic operators of the type that
implements it. `type(itself)` names that type in their signatures:

```fortran
abstract interface :: IReducible
    initial(n)
        integer, intent(in) :: n
    end initial
    elemental function operator(*)(lhs, rhs) result(res)
        type(itself), intent(in) :: lhs, rhs
        type(itself) :: res
    end function operator(*)
    elemental function operator(*)(lhs, rhs) result(res)
        type(itself), intent(in) :: lhs
        integer, intent(in) :: rhs
        type(itself) :: res
    end function operator(*)
end interface IReducible
```

An initializer declares no result; its result is the implementing type. An
operator requirement is a function of two operands, at least one of type
`itself`, for `+`, `-`, `*`, `/`, `**` or a comparison. As for a defined
operator, its operands are nonoptional data objects with `intent(in)` or the
`value` attribute. Requirements of one operator, or several initializers, can
be overloaded with different signatures; the same signature twice is
diagnosed. Neither has a receiver. A requirement is identified by its operation
and signature, not by a name: a child trait can add an overload of an operator
that its parent requires, and equal requirements in a trait hierarchy are bound
to the same procedure.
`type(itself)` in a message, other than its receiver, is not implemented
yet. Like a trait with associated types, a trait with an operator requirement
is only a generic constraint, not a runtime `class(...)` view; a receiver
alone does not make a trait one.

A trait whose only requirements without a receiver are initializers, such as
the paper's `ICastable`, its child `IAdmissible` or the combination
`ICastable + IPrintable`, is also a runtime view (paper inline-12 and
inline-13). An initializer is required for conformance: a type is packed into
such a view only through a conformance that binds it, and a conformance that
binds none is diagnosed. It is not callable through an object, so the view's
contract has no slot for it and a view dispatches only the messages; a view of
`ICastable` alone has no slot and is inspected with `SELECT TYPE`. `itself`,
the result of the initializer, does not prevent the view. Values are still
constructed through the type, `MyType(n)`, or a generic `T(n)`. A generic
binder constrained by such a trait is not erased through the view
(`ASRUtils::trait_parameter_contract` is null for a trait with requirements
without a receiver): it is a static specialization or, in a runtime generic
message, is erased with its conformance's dictionary like any protocol binder
(see "Open protocol runtime generic methods"). The predicates are
`ASRUtils::trait_member_is_initializer`, `trait_has_operations` and
`trait_runtime_view_admissible`; the verifier requires that a runtime contract
belongs to an admissible trait and has one slot per message, none per
initializer. `traits_runtime_initializers_01` checks owners, borrowed views,
the combination, projection and `SELECT TYPE` of separately compiled
contracts and conformance.

A derived type binds them in an `implements` statement of its module:
`initial :: f` lists initializers, which also overload the constructor, and
`procedure, static :: operator(*) => f, g` lists static operator procedures,
which have no passed-object argument. Each requirement is bound to the one
listed procedure whose signature matches it with `itself` replaced by the
type, including PURE and ELEMENTAL; no match, several matches and an operator
procedure that matches no requirement are diagnosed. An initializer
requirement can also be bound to an initializer the type already has: the
specifics of the generic that overloads its constructor in the unit that
declares it, which are the `initial ::` bindings of its definition and of the
implements statements, with or without traits, of that unit. By the approved
rule TD-33 of the [decisions record](traits-decisions.md), the specifics of a
standard interface named like the type in that unit count as well. Such a
procedure implements the requirement only if its result is exactly a
nonpointer, nonallocatable scalar `type(MyType)` and its dummy arguments match
the requirement's in type, kind, rank, intent, optionality and the value
attribute; any other procedure of the interface, such as one returning
another type or an allocatable result, remains an ordinary overload. In this
prototype the implicit structure constructor does not implement an
initializer requirement; whether it can is an open question of the proposal
(OQ-05). The type conforms only where an `implements` statement or attribute
names the trait. This applies
whether the type's `implements` attribute adopts the trait (paper inline-09)
or a later implements statement acknowledges it, also an empty one in another
module that only imports the type (paper inline-06). The same signature
comparison selects the initializer, so a concrete `MyType(args)` and a generic
`T(args)` call the same function; the conformance references it where it is
defined, so a private initializer stays private and a loaded module is not
modified. `traits_initializers_04` and the separately compiled
`traits_initializers_05` check both forms and a constructor interface with
private procedures; `continue_compilation_traits_binding_completion` checks a
non-exact result, the structure constructor and a missing acknowledgement.
Operator bindings and the
`static` attribute are only valid in an `implements` statement: in a type
definition, `generic :: operator(*) => f` binds a type-bound operator and
NOPASS a procedure without a passed object. An intrinsic type acknowledges its
intrinsic conversion and operators, which cannot be redefined:

```fortran
implements (IReducible + IPrintable) :: real
    procedure, pass :: output
end implements real
```

The conformance owns one procedure per acknowledged requirement that applies
the intrinsic conversion (`int`, `real` or `cmplx` with the type's kind) or
operation, and its result must be the required type; equal requirements that
one conformance, or conformances of one unit, acknowledge for a type share that
procedure.

In a generic body, `T(args)` calls the initializer requirement of `T`'s
constraints that accepts the arguments, and an intrinsic operator with an
operand of type `T` calls the operator requirement that accepts both operands,
by type, kind and rank as generic resolution does; an elemental requirement
also accepts conformable arrays. No implicit conversion applies, and no or
several accepting requirements are diagnosed. The actual arguments of `T(args)`
are checked as for an ordinary call, so one associated with an initializer
argument that has `intent(out)` or `intent(inout)` must be definable. Equal
requirements of composed traits are one requirement. Specialization calls the
bound procedures statically. Where a conformance is visible, its static
operator bindings also apply to values of the type as defined operators, when
no ordinary operator does.

The paper's `overloading.f90` is registered through
`traits_paper_functional.py`, which also requires that the original without
its provider `USE` is rejected, and as the native
`test_paper_separate_overloading_{normal,fast}` CTests, which check that the
main program owns the specializations and calls the initializer, operators and
output that `my_type` and `real_type` define. `traits_protocol_01` covers
derived, `integer`, `real(real64)` and `real(real32)` implementations,
overloads, forwarding, composed constraints and static operators on concrete
values, with a standard-Fortran oracle.

## Intrinsic types and explicit provider imports

An implementation can add ordinary messages to a scalar `integer`, `real`,
`complex`, or `logical` type of a concrete kind:

```fortran
module real64_module
    use iso_fortran_env, only: real64
    abstract interface :: IPrintable
        subroutine output(self)
            type(itself), intent(in), pass :: self
        end subroutine
    end interface
    implements IPrintable :: real(real64)
        procedure, pass :: output
    end implements real(real64)
contains
    subroutine output(self)
        real(real64), intent(in) :: self
        print *, "I am ", self
    end subroutine
end module

program printy
    use iso_fortran_env, only: real64
    use real64_module
    real(real64) :: y
    y = 4.9d0
    call y%output()
end program
```

The provider `USE` is required. Importing only `real64` from `iso_fortran_env`
does not discover other modules, and putting the provider and client in the
same source file does not change their visibility. Unrestricted provider
imports and explicit facade re-exports use the existing public conformance
records. An `ONLY` list containing an unrelated constant, or an empty `ONLY`
list, does not import intrinsic conformances. Named conformance import syntax
is not introduced by this implementation.

This is an intentional deviation from the proposal's provider-independent
augmentation rule, discussed in
[difference-scheme/Traits-for-Fortran#2](https://github.com/difference-scheme/Traits-for-Fortran/issues/2).
`traits_paper_printy.f90` preserves the original paper example except for one
`use real64_module` statement and the explicit receiver of `output` that TD-36
of the [decisions record](traits-decisions.md) requires. Its native driver
checks both adaptations, by reverting them to the paper's bytes, and the
printed value, and compiles a provider, facade and generic client in separate
compiler invocations.

Intrinsic type and kind identity are exact: a conformance for `real(8)` does
not also cover `real(4)` or `integer(8)`. Kind selectors use ordinary Fortran
constant resolution, including imported kind parameters; an explicitly typed
`END IMPLEMENTS` must name the same resolved type. PASS, named non-first PASS,
NOPASS and static trait-constrained generic calls reuse the derived-type
conformance and specialization machinery. The receiver of an intrinsic type is
the scalar variable before `%`, with the receiver's INTENT: a message with an
`intent(inout)` or `intent(out)` receiver needs a definable variable. Passed
objects remain nonpointer and nonallocatable. Intrinsic operations are not
redefined.

This slice supports direct scalar-variable receivers and static generic
specialization. Character targets, kind wildcards, array receiver calls and
intrinsic payloads in runtime trait views/owners are not added.

## Adopting traits in a derived type

A type can instead adopt contracts in its declaration. Its ordinary type-bound
procedures supply the implementations; a second `implements` block is not needed:

```fortran
type, sealed, implements(IValue) :: Box
    integer :: value
contains
    procedure :: get_value => box_value
end type
! In the module's CONTAINS section:
function box_value(self) result(res)
    type(Box), intent(in) :: self
    integer :: res
    res = self%value
end function
```

`sealed` prohibits extension by `EXTENDS`, including through renamed imports.
It permits an exact `TYPE(Box)` passed-object dummy instead of requiring
`CLASS(Box)`. A sealed type may itself extend a nonsealed type, but it cannot
also be abstract. Ordinary visibility and binding/override rules still apply.
A binding's passed object has the INTENT of its message's receiver (see
"Receivers").
Calling a nonpolymorphic sealed receiver through scalar `CLASS(Box)` storage
uses an explicit `ClassToStruct` receiver in ASR. The call retains the original
payload rather than passing a polymorphic wrapper to a concrete procedure.
An override reached through a nonsealed ancestor instead has an explicit typed
dispatch adapter. The original procedure remains the nominal implementation;
only its inherited virtual slot uses the adapter. The adapter borrows the
payload, preserves named PASS positions and leaves OUT-entry cleanup to the
original procedure. It does not clone implementation locals.

This prototype supports such adapters for ordinary subroutines and scalar
numeric/logical function results, also for the member slots of a generic
override (see "Overriding generic bindings"). Indirect receivers and
lifetime-bearing results (including arrays, pointers, allocatables, derived
values and character results) still receive an explicit unsupported diagnostic
when they need this adapter. They require transparent result-slot forwarding,
not an extra value copy. This restriction does not apply to existing ordinary
CLASS overrides or sealed methods that do not override an ancestor slot.

`implements(IParent + IChild)` adopts multiple interfaces, not multiple storage
parents. When combined with `extends(Parent)`, `extends` must come first.
The child retains its own nominal identity and actual parent component.
Inherited ordinary bindings satisfy requirements, and ordinary overrides
replace those bindings in the child's conformance. A method whose receiver is
an ancestor must take that ancestor polymorphically. Static adapters and runtime
witnesses use ordinary typed procedure calls; recovering a trait payload does
not relabel it as its method's receiver type.

An abstract type can adopt a trait without supplying every method. It need not
invent ordinary `procedure(...), deferred` bindings for those missing methods.
Every concrete descendant must complete all inherited obligations, including
ones inherited through intermediate abstract types. Partial implementations
are signature-checked, and missing concrete implementations receive semantic
diagnostics. Existing ordinary `DEFERRED` bindings remain supported and must
also be fulfilled. An explicit, retroactive `implements` **block** still cannot
target an abstract type.

As an abstract Java class that implements an interface, an abstract adopter
leaves the messages it does not bind to its extensions, and they are still
messages of the adopter: a further report, a variation of the paper's
`abstract_new.f90`, calls `c%method2()` with `class(Parent), allocatable :: c`
holding a `Child`. A call through an object whose declared type adopts the
trait, or has an ancestor that does, but binds no procedure of that name
dispatches through a view of the object (`TraitDiscover`), the conformance of
its dynamic type found in that type's runtime conformance table, which every
concrete extension has. Such an object is passed to a trait-object dummy the
same way, while an adopter that binds every message forms its view from its
own bindings, as before. A message with a defining receiver requires a
definable object. `traits_abstract_adopter_01` calls messages through two
levels of abstract types, a component and a type that binds one message
itself, and passes the objects to trait-object dummies;
`traits_abstract_adopter_01` in `tests/errors` checks the definability
diagnostic.

The declaration's nominal obligations and each completed conformance survive
module serialization, `ONLY`, renaming, and re-export. An unrelated type does
not acquire a conformance merely by having matching methods or layout. A
static-only trait can still supply its runtime-eligible ancestor interfaces;
an unsupported extra message does not disable those subsets.

This currently supports nonparameterized adopting types in modules and main
programs, within the existing static and runtime domains; initializers,
trait-valued components and closed numeric generic messages are described in
their own sections. A type-bound binding of a generic procedure names the
procedure through an import in the type's module, so clients that load the
module resolve it like any other binding. Its own binding-table entry is
null; a binding whose type parameters are all closed type sets also has
member slots, through which calls through `CLASS(Base)` storage dispatch, and
an extension can override it (see "Overriding generic bindings"). Overriding
an ordinary binding with a generic procedure, or a generic binding with an
ordinary procedure, is diagnosed. Generic derived types are described in
their own section. A type declared in a BLOCK construct cannot adopt traits
yet; `continue_compilation_traits_02` diagnoses it.

### Overriding generic bindings

An extension overrides a binding of a generic procedure whose type parameters
are all closed type sets with a generic procedure that binds the same
parameters, with the same constraints in the same order, and has the same
interface apart from the passed object (TD-44):

```fortran
type, implements(ISum) :: SimpleSum
contains
    procedure :: sum
    procedure :: basic_sum
end type
type, sealed, extends(SimpleSum), implements(ISum) :: PairwiseSum
contains
    procedure :: sum    ! function sum{INumeric :: T}(self, x), self type(PairwiseSum)
end type
```

Such a binding has one *member slot* per member tuple of its parameters'
type sets, in the order of a runtime contract's member slots (see "Closed
numeric runtime generic methods"): a binding of the same type, named like the
generic binding followed by the tuple's position in braces, which binds the
procedure's provider-owned member entry for that tuple, the same entry a
runtime witness of the procedure uses. A nonsealed type of a module, and every
instance of a nonsealed generic type, has member slots for each such binding,
since an extension may override it; an override fills the inherited slots
with its own member entries, through dispatch adapters for a sealed type's
nonpolymorphic passed object.

A call through a polymorphic object whose declared type has member slots for
the binding, `class(SimpleSum) :: s` in `s%sum(x)`, is an ordinary type-bound
call of the slot of its type arguments, so the dynamic type's override runs,
also when the call resolves through a conformance that binds the type's own
type-bound procedure. A call through a nonpolymorphic object, or through a
sealed declared type, stays a static specialization. Inside a generic
procedure, a call whose type arguments are the procedure's own parameters is
a [`DeferredMethodCall`](asr_nodes/expression_nodes/DeferredMethodCall.md),
which the template instantiator turns into the call of the substituted
tuple's slot. So is any such call through a `class` object of a nonsealed
generic type inside its own package, whose definition has no slots; it
dispatches through the slots of the instance its method is copied into. An inherited generic `sum` calling `self%basic_sum(x)`, and a
generic consumer calling `object%sum(x)` on its `class(SimpleSum)` dummy,
therefore reach the extension's overrides.

A binding whose type parameters are each constrained by one protocol trait
with a dictionary, such as the open `INumeric` of "Open protocol runtime
generic methods", has one *open slot* instead: a binding of the same type
named like the generic binding followed by `{}`, which binds the procedure's
provider-owned erased entry, the same `TraitErasure` a runtime witness of the
procedure uses. A call through a polymorphic object whose declared type has
the slot passes the conformance dictionary of each type argument after the
message's arguments, as a runtime call does, and dispatches through the slot,
so the override runs for any type argument that conforms, also one whose
conformance is declared after the provider is compiled. A generic procedure
that forwards its own type parameter passes its own dictionary, and an
inherited generic method, also of a generic type's instance, calls the slot
with the dictionary of its binder, erased or concrete. Inside a generic
type's package the call is a `DeferredMethodCall`, which the instance's copy
of the method turns into the call of the instance's open slot once its type
arguments are concrete or erased. An override fills the slot with its own
erased entry. A procedure whose local storage cannot be erased gets no open
slot and is reached by static calls only; overriding it is diagnosed. A body
that cannot be erased otherwise is found once all bodies of the translation
unit exist: its slot is then removed, unless it is overridden or a call
dispatches through it, which is diagnosed with the construct that the body
cannot erase.

```fortran
type, extends(SimpleSum{V}) :: PairwiseSum{ISum :: V}
contains
    procedure :: sum    ! function sum{INumeric :: T}(self, x), INumeric a protocol
end type
```

Overriding a binding whose type parameters are neither all closed type sets
nor each constrained by one protocol trait (an open nominal constraint, a
binder with several constraints, or a character length wildcard), overriding
in a type declared outside a module, a sealed override of an open slot, whose
dispatch adapter would need an erased result, and a dispatching call of a
generic subroutine with deferred type arguments through a member slot are
diagnosed as not implemented. Fortran output prints a call through a member
slot as the generic binding with explicit type arguments, a call through an
open slot as the generic binding, and omits the slots from type definitions.
`traits_generic_override_01` (with its standard-Fortran oracle) covers
concrete, inferred and explicit type arguments, inherited generic methods,
generic consumers, sealed and nonsealed overrides, NOPASS bindings,
subroutines and the extension's conformance; `traits_generic_override_02`
overrides a separately compiled provider's bindings and specializes its
generic consumers in the client. `traits_generic_override_03` overrides open
protocol bindings of a module type, through views and a forwarding generic
procedure, and of a generic type's instance, whose override recurses through
its own open slot; `traits_generic_override_04` overrides the open slots of a
separately compiled provider, also in a late extension, and
`traits_interop_ocp` runs the maintainer's interoperability variant of the
paper's `ocp.f90`. `continue_compilation_traits_10` and `_11` check the
diagnostics.

The module-only paper examples `extends_parent.f90` and `abstract_new.f90`,
unchanged except for their recorded TD-36 explicit receivers, are registered
through `traits_type_adoption.py` in normal and fast native CTests. They are
verified and compiled to objects, **not run**: their illustrative output-method
bodies do not define output values. `traits_type_adoption_01` and `_02` supply
defined-output controls for dispatch, layout, overrides, lifetime, ordinary
deferred bindings, and separate modules. `_03` checks concrete sealed receivers
through ordinary polymorphic dummies, pointers and owners, including a
non-first named passed object. `_04` checks separate ancestor-slot dispatch,
pure/optional and named-PASS forwarding, unchanged static/runtime conformance,
and absence of extra FINAL calls. `_05` checks exactly-once receiver and
ordinary-argument OUT cleanup, allocatable slots, and dummy-dependent array
bounds. The standard-Fortran oracles test the corresponding storage and
dispatch behavior with GFortran and LFortran. The dispatch work also repairs
the ordinary non-first-PASS paths that previously failed in the preserved
baseline, rather than excluding those controls from LLVM.
`traits_paper_type_adoption/simple_sum.f90` preserves only the first two
modules of the paper's `mixed.f90`, establishing its sealed/type-adoption
prerequisite, not acceptance of the full OO program. Fixture hashes and
extraction provenance are recorded beside those files.

## Constraining a generic procedure

```fortran
function read_value{IValue :: T}(x) result(res)
    type(T), intent(in) :: x
    integer :: res
    res = x%get_value()
end function read_value
```

The generic body is checked against the declared trait, even if the procedure
is never called. It cannot use additional methods merely because one concrete
type happens to provide them.

Given `type(Box) :: value`, both `read_value(value)` and
`read_value{Box}(value)` select the same concrete implementation. An explicit
type argument must agree with the ordinary actual arguments. If those arguments
cannot determine a type parameter, provide it explicitly.

See `integration_tests/traits_static_01.f90` for a complete example with two
unrelated implementing types and checked runtime results.

### Unconstrained parameters and `AnyType`

A generic parameter without a constraint admits every type, intrinsic or
derived. `AnyType` is the predefined empty trait, which every type satisfies,
so `{AnyType :: T}` means the same as `{T}`:

```fortran
function id{U}(x) result(r)
    type(U), intent(in) :: x
    type(U) :: r
    r = x
end function id

subroutine scaled_copy{INum :: T, AnyType :: U}(x, y, sx, sy)
    type(T), intent(in) :: x
    type(U), intent(in) :: y
    type(T), intent(out) :: sx
    type(U), intent(out) :: sy
    sx = x + x
    sy = y
end subroutine scaled_copy
```

Both `id(p)` and `id{Pair}(p)` call the instance for `type(Pair)`; a
procedure may mix constrained and unconstrained parameters, and a generic
binding of a derived type may have unconstrained parameters. An unconstrained
parameter has no operations: its values are only declared, assigned and
passed on, as for an unconstrained parameter of a generic type. Its arguments
carry no evidence. In a trait combination, `AnyType` is the identity:
`AnyType + INum :: T` is `INum :: T`, and `AnyType` has no associated types.

Like an intrinsic type name, `AnyType` and the meta-trait name `Trait` need no
USE and are not reserved: a variable or a procedure may be named `anytype` or
`trait`. Before `::` in a generic parameter list, `AnyType` always denotes the
predefined trait. A derived type or a trait cannot be named `AnyType` or
`Trait` (as F2023 7.5.2.1 forbids naming a derived type after an intrinsic
type). The intrinsic module `generics` does not export `AnyType`.

A templated procedure whose deferred arguments are all types and which has no
requirements, `template function g{t}` with `deferred type :: t`, has the same
representation, so a reference to it also infers its type arguments from the
actual arguments. Inside any other template (a TEMPLATE construct, or a
templated procedure with requirements or deferred constants or procedures),
whose deferred types are not generic parameters, such a procedure is still
instantiated as a templated procedure. Without the TEMPLATE prefix, `subroutine swap{t}(x, y)` declares a
generic procedure, so a `deferred type :: t` statement in it is an error.

See `integration_tests/traits_anytype_01.f90`.

### Trait parameters and conformance constraints

A generic parameter declared with the predefined meta-trait `Trait` ranges
over traits, not types (DI extension E1). Its argument is a trait, given
explicitly or inferred from a trait object passed for a `class(P)` dummy:

```fortran
function resolve{Trait :: P}(self) result(res)
    type(Container), intent(in) :: self
    class(P), allocatable :: res
    integer :: i
    do i = 1, 3
        select type (obj => any_object(self, i))
        class is (P)
            res = obj
            return
        end select
    end do
    error stop "no registration"
end function resolve
```

With `procedure :: resolve` bound to a sealed `Container`,
`cont%resolve{IClient}()` and `cont%resolve{ILogger}()` are static instances
in which `P` is the trait: `class(P)` declares a trait object of it (a dummy,
a local, an allocatable result) and `class is (P)` is the ordinary
conformance query for it (see "Conformance queries in SELECT TYPE"). The
query of an instance also finds the retroactive conformances visible where
the generic is defined or where it is instantiated. A trait parameter can be
passed on to another generic, `kept{P}(view)`.

Inside the generic the trait is unknown, so `class(P)` objects have no
messages: they are declared, assigned, allocated, queried and passed on. A
trait is not a type, so `type(P)` and `type is (P)` are errors, as are a type
argument for a trait parameter and a trait argument for a type parameter.
`Trait` is not reserved, and a variable may be named `trait`.

The constraint of a parameter can be an earlier trait parameter of the same
list (E2):

```fortran
function wrap{Trait :: P, P :: U}(x) result(r)
    type(U), intent(in) :: x
    class(P), allocatable :: r
    r = x
end function wrap
```

`P :: U` requires the type bound to `U` to implement the trait bound to `P`,
which is checked where the generic is instantiated:
`wrap{ILogger}(Printer())` is an error, "type 'printer' does not implement
trait 'ilogger', as required for generic parameter 'u' of 'wrap'". In the
generic, `U` has no operations, but a `type(U)` value converts to `class(P)`,
in an assignment or as an actual argument. Leading explicit type arguments can
be given alone and the call infers the others, so `wrap{IShow}(A(3))` infers
`U`.

Not yet implemented: trait combinations such as `IA + IB` as arguments of a
trait parameter, a constraint combining `P` with other traits, conformance
constraints `P :: U` of generic derived types (their trait parameters are
described under "Trait parameters and procedure components of generic
types"), associate names of
`class(P)` objects, `select type` on a `class(P)` selector, a `class is (P)`
guard together with other trait guards in one `select type`. A generic
message with trait parameters can be called through a trait object (see the
next section). Arrays of `class(P)` objects are described under "Arrays of
trait objects of a trait parameter"; they are not yet implemented in a
generic procedure that implements a trait's message with trait parameters
(E10), even when the program only calls it statically.

A generic message with trait parameters can also be called through a generic
parameter that its trait constrains, `reg%add{ILogger}(make_logger)` for
`setup{IRegistry :: R}(reg)`. Its generic requirement copies the message's
trait parameters and conformance constraints `P :: U` with fresh binders
(`create_generic_trait_requirement`); a call is checked against them where
the generic is defined, and the conformance selected for the concrete type
argument of `U` is recorded as the evidence of the specialization. A
generic that forwards its constrained parameter, `nested{IRegistry :: R}`
calling `setup(reg)`, binds the specialization to the same specialization of
its own requirement, and the recorded conformances to its constraints of
the same binders: a conformance constraint `P :: U` names its trait by a
binder of the requirement, so it takes the caller's conformance constraint
whose parameter and trait binder have the same positions
(`bind_trait_requirement_specializations`). The specialization records a trait argument as an unused local trait object of
the trait, since the instantiation does not copy a trait parameter's
declaration. Dummy procedures whose interfaces use the generic parameters,
`procedure(ctor1{T1,U})`, correspond when their interfaces do with the
parameters mapped (`trait_types_equal`), for conformance and for the
requirement's copy. The call of a requirement in a generic body keeps the
function form of its dummy procedures' interfaces when
`subroutine_from_function` lowers an actual function returning a derived
type to a subroutine; the generic body is never code-generated, so the
verifier does not compare these interfaces.

See `integration_tests/traits_trait_param_01.f90`,
`integration_tests/traits_trait_param_02.f90`,
`integration_tests/traits_trait_param_03.f90` (a generic constraint) and the
diagnostics in `tests/errors/continue_compilation_traits_trait_param.f90`.

### Generic messages with trait parameters through trait objects

A message of a trait may have trait parameters, and may be called through a
trait object (DI extension E10):

```fortran
abstract interface :: IResolver
    function resolve{Trait :: P}(self) result(res)
        type(itself), intent(in), pass :: self
        class(P), allocatable :: res
    end function resolve
end interface IResolver

class(IResolver), allocatable :: r
class(IClient), allocatable :: c
r = cont
c = r%resolve{IClient}()

function create1{Trait :: T1}(c) result(r)   ! inside a generic
    class(IResolver), intent(in) :: c
    class(T1), allocatable :: r
    r = c%resolve{T1}()
end function create1
```

A type implements it with a generic procedure of the same parameter list,
such as a sealed `Container`'s `resolve{Trait :: P}`, whose body may use
everything E1 allows: `class(P)` objects, `select type` with `class is (P)`,
`type_name{P}()`, and `P` passed on to other generics, also through trait
objects. Calls on a `type(Container)` stay static instances. The slot of
`resolve` in `Container`'s witness for `IResolver` holds a single *erased*
copy of the implementation, compiled once in the implementing module (a
`TraitErasure`), whatever trait arguments later callers use.

**Trait descriptors.** The erased copy receives each trait argument as a
hidden trailing argument, a *trait descriptor*: a constant record of the
trait's slot count and its unqualified and qualified names, defined
identically (`linkonce_odr`) by every translation unit that names the trait.
Its address is the trait's identity, the same identity the runtime
conformance tables use, so the conformance runtime is unchanged. A call
through the trait object passes the descriptor of the trait argument after
the message's arguments and any conformance dictionaries (a `TraitDescriptor`
of the trait's runtime contract); inside a generic, `c%resolve{T1}()` passes
the descriptor of `T1`, which each static instance replaces with its trait's
descriptor, and an erased copy that passes its own `P` on passes the
descriptor it received. The result `class(P)` of the call is a trait object of
the trait argument, here `class(IClient)`.

**The erased copy.** Its `class(P)` objects are trait objects of the trait the
caller passes: their type is a `TraitObjectType` whose contract is the copy's
descriptor dummy. A trait object header is `{vptr, payload, lifecycle,
slot 0, ..., slot n-1}` inline, so its size depends on the trait: in the
erased copy `n` is read from the descriptor. Owners are heap headers of
`3 + n` words, allocated and copied with the size read from the descriptor;
the view of a `class is (P)` guard is a header of that size allocated in the
entry block. `class is (P)` asks the runtime conformance table of the dynamic
type for the descriptor's identity and builds the view from the witness
table found, `res = obj` copies that view into the result, and
`type_name{P}()` and `type_name{P}(qualified=.true.)` read the descriptor's
names (`TraitDescriptorName`). The result is returned, as an allocatable
result through a slot is, in a result variable of the caller, the last
argument once results are lowered; the slot's witness adapter copies the
erased copy's result there.

A message may have several trait parameters, each with its descriptor, an
allocatable `class(P)` result of one of them or an integer or logical
result, and numeric or logical scalar arguments besides the receiver. Not yet
implemented through trait objects: `class(P)` arguments, messages mixing trait
parameters with type parameters, other results, overloaded generic messages
(see "Overloaded generic messages in traits"), and a call that mixes a
forwarded and a concrete trait argument; declaring a trait object of a trait
with such a message is diagnosed.

**Known gap.** An erased `class is (P)` finds only the conformances declared
with the dynamic type: `implements(...)` in its definition, also inherited,
and the implementation blocks of its own module, which its runtime
conformance table records. A static instance also sees the retroactive
conformances visible where it is defined or instantiated; the erased copy
does not know where it is called, so a conformance visible only there,
declared in a third module, is not found and the guard does not match (its
`class default`, if any, runs). The DI container is not affected: all its
conformances are on the types. Generic messages whose type parameters range
over types keep the member slots and dictionary passing described under
"Generic messages".

See `integration_tests/traits_trait_param_runtime_01.f90`,
`integration_tests/traits_trait_param_runtime_02.f90` (a missing registration
reaching `error stop` in the erased copy) and the diagnostics in
`tests/errors/continue_compilation_traits_trait_param.f90`.

### Partially explicit and mixed type arguments

The leading type arguments of a generic procedure can be given and the call
infers the others from its actual arguments (DI extension E5):

```fortran
r = pair{integer}(1, 2.5)          ! T given, U inferred as real
call cont%register{ILogger}(x)     ! P given, U inferred from x
```

This holds for generic functions and subroutines and for type-bound generic
procedures. A trait parameter that is used only in the body cannot be
inferred, so such parameters come first and are given. Too many type
arguments, "too many generic type arguments: 'pair' has 2 generic
parameters, but 3 type arguments are given", and a parameter that remains
undetermined, "cannot infer generic type parameter 'u'; provide it
explicitly", are errors. Keyword type arguments name the parameters as
before.

Inside a generic, the type arguments of a call can mix binders of the
enclosing generic, forwarded, with concrete types, explicit or inferred:

```fortran
function make{Trait :: P}(n) result(r)
    integer, intent(in) :: n
    class(P), allocatable :: r
    r = wrap{P}(A(n))              ! P forwarded, U = A
end function make

function nested{INum :: T}(x) result(r)
    type(T), intent(in) :: x
    real :: r
    r = pair{T, real}(x, 1.25) + pair(x, 2.5)
end function nested
```

The call is checked where it is made: a concrete argument must satisfy its
constraints, and a forwarded binder's declared constraints must imply those
it is passed to. As for a call that only forwards, its specialization belongs
to the enclosing generic; when an instance of the enclosing generic binds it,
its requirements are resolved again with every type argument known and its
body is instantiated. A concrete argument keeps the conformances selected
where the call was checked; a forwarded one has those of the instance's own
type argument. With `U` forwarded and `P` concrete, a nominal constraint of
`U`'s binder must imply the trait.

A conformance constraint `P :: U` with `P` forwarded and `U` concrete is
checked only when the enclosing generic is instantiated, against the
conformances of `U` visible at the call: `make{IShow}()` with
`wrap{P}(Plain())` reports "type 'plain' does not implement trait 'ishow', as
required for generic parameter 'u' of 'wrap'" at that call. Until then the
specialization is only its signature, a `Function` with deftype `Interface`.
Such a generic is instantiated in the unit that defines it; instantiating it
from a separately compiled unit is an error, not implemented yet. Calls
through trait objects and generic messages called through a constrained type
parameter still require all type arguments to be forwarded or all concrete.

See `integration_tests/traits_partial_type_args_01.f90` and the diagnostics in
`tests/errors/continue_compilation_traits_partial_type_args.f90`.

### The `type_name` intrinsic

`type_name{P}()` is the name of the type or trait `P` (DI extension E7), a
`character` value with the letter case of the declaration:

```fortran
key := type_name{P}(qualified=.true.)   ! "ILoggerMod::ILogger"
error stop "No registration available for " // type_name{P}() // "!"
```

`P` is one type argument: a derived type, a trait, an intrinsic type, an
instance of a generic derived type, or a generic parameter. The optional
logical argument `qualified`, a constant expression, prefixes the names of
the scoping units that contain the declaration, each followed by `::`:

| Argument | `type_name{P}()` | `type_name{P}(qualified=.true.)` |
| --- | --- | --- |
| type `SquareBox` of module `ShapesMod` | `SquareBox` | `ShapesMod::SquareBox` |
| trait `ILogger` of module `ILoggerMod` | `ILogger` | `ILoggerMod::ILogger` |
| type `Point` of program `Main` | `Point` | `Main::Point` |
| type `Local` of procedure `f` of module `M` | `Local` | `M::f::Local` |
| `Holder{SquareBox}` of `Holder` in module `G` | `Holder{SquareBox}` | `G::Holder{SquareBox}` |
| `real(8)`, `integer`, `character(len=3)` | `real(8)`, `integer(4)`, `character(len=3)` | the same |

A use-renamed type has its declared name. A main program without a PROGRAM
statement adds no prefix. The qualified name is unique within a program, so
the container of the DI extension uses it as its key.

Like other intrinsic procedures, `type_name` needs no USE and is not
reserved: a variable or a procedure named `type_name` hides it in its scope.
Where `P` is known, the reference is a character constant, which can initialize
a named constant: `character(*), parameter :: n = type_name{SquareBox}()`.
Inside a generic, where `P` is a type or trait parameter, it is a
`DeferredTypeName` that the instantiator replaces with the constant of each
instance, also when `P` is passed on to another generic, or, in the erased
copy of a generic message where `P` is a trait parameter, with a read of the
caller's trait descriptor (E10). It is then not a
constant expression of the generic body. Its type there is a deferred-length
character, so `key := type_name{P}()` declares `character(:), allocatable`
(see below).

The derived type and trait record their declared spelling in
`Struct`/`Trait` `qualified_name`, which separately compiled modules keep.
`type_name` without exactly one type argument, with an argument that is not a
type or a trait, or with a `qualified` argument that is not a logical
constant is an error.

`:=` declares a variable of the type of its value. For a character value whose
length is known only at run time (a deferred-length function result, `trim`,
an assumed-length dummy, or a length computed from variables), the variable is
`character(:), allocatable`, so later assignments reallocate it; a constant
length stays constant, as for `c := "abc"`.

See `integration_tests/traits_type_name_01.f90`,
`integration_tests/infer_walrus_string_01.f90` and the diagnostics in
`tests/errors/continue_compilation_traits_type_name.f90`.

### Generic abstract interfaces and inference through dummy procedures

An abstract interface body can have a generic parameter list, exactly like a
generic procedure (DI extension E4):

```fortran
abstract interface
    function ctor1{Trait :: T1, U}(a) result(res)
        class(T1), intent(in) :: a
        type(U) :: res
    end function ctor1
end interface
```

Its parameters can be constrained, unconstrained or trait parameters, and
the body can be a function or a subroutine. An *instance*, `ctor1{T1,U}` or
`ctor1{ILogger,Client}`, can be used wherever an abstract interface name can
be: `procedure(ctor1{T1,U}) :: ctor` for a dummy procedure,
`procedure(ctor1{ILogger,Client}), pointer :: p` for a procedure pointer and
`procedure(ctor1{ILogger,Client}), pointer, nopass :: make => null()` for a
procedure-pointer component. Every type argument is given, positionally or
by keyword; it is a concrete type or trait, or a parameter of the innermost
enclosing generic procedure or generic derived type. The generic name alone,
`procedure(ctor1)`, is an error, "generic interface 'ctor1' needs type
arguments", as is a wrong number of type arguments.

With concrete type arguments the instance is the ordinary specialization of
the generic, with the usual constraint checks, a `Function` with deftype
`Interface` in the scope that declares the entity (for a component, the
scope that hosts its type). With parameters of an enclosing generic, which
is still being declared when its dummies are, the instance is instantiated
directly into the declaring scope, as `__instance_ctor1_t1_u`, and copied
with that scope when the enclosing generic is instantiated, like an
interface body there. Its constraints are checked once those of the
enclosing generic exist: a forwarded parameter's declared constraints must
imply those of the interface's parameter.

When a generic procedure has a dummy procedure whose interface mentions its
parameters, a call infers them from the actual procedure:

```fortran
function build1{Trait :: T1, U}(ctor, a) result(r)
    procedure(ctor1{T1,U}) :: ctor
    class(T1), intent(in) :: a
    type(U) :: r
    r = ctor(a)
end function build1

function make_client(logger) result(self)
    class(ILogger), intent(in) :: logger
    type(Client) :: self
    ...

c = build1(make_client, lg)           ! T1 = ILogger, U = Client
cl = register1{IClient}(make_client, lg)  ! P given, T1 and U inferred (E5)
```

`bind_type_parameter_from_actual` walks the interface of the dummy and that
of the actual procedure (`bind_type_parameters_from_procedure`): the dummy
arguments by position, and the result. `class(T)` of a trait parameter binds
the trait of the actual's `class(ITrait)` dummy, `type(U)` binds the derived
type, and an intrinsic type binds the type and kind. The characteristics must
agree exactly after substitution, as for any actual procedure (F2023
15.5.2.9): both are functions or both subroutines, with the same number of
dummy arguments, and each has the same intent, optional and value
attributes, rank, allocatable and pointer attributes and type, without
passed-object adaptation or conversion to a trait object. A mismatch names
the procedure, the dummy procedure and the difference, for example
"procedure 'half_inout' does not match the interface of dummy procedure 'f':
dummy argument 'x' has intent(inout), but the interface requires
intent(in)". A parameter that the actual procedure does not determine is
"cannot infer generic type parameter".

The actual procedure can be a module procedure, an external procedure with an
explicit interface, a procedure pointer or procedure-pointer component, or
a dummy procedure. A dummy procedure or procedure pointer whose interface is
an instance such as `ctor1{T1,U}` of the enclosing generic forwards its
parameters, so `build1(ctor, a)` inside another generic with
`procedure(ctor1{T1,U}) :: ctor` binds build1's `T1` and `U` to that
generic's. Calls through the dummy or the pointer, `r = ctor(a)` or
`r = p(a)`, are ordinary calls: in the generic they use its parameters, and
an instance's copy of the dummy has the substituted interface. A `type(U)`
result converts to `class(P)` under `P :: U`, as any value of type(U) does.

A procedure-pointer component of a generic derived type can have an instance
of a generic interface with the type's parameters,
`procedure(map1{T,U}), pointer, nopass :: f`; each instance of the type has
the substituted interface. A constructor reference infers the type's
parameters from the actual procedure given for such a component (E8b, see
"Trait parameters and procedure components of generic types").

See `integration_tests/traits_generic_interface_01.f90`,
`integration_tests/traits_generic_interface_02.f90` and the diagnostics in
`tests/errors/continue_compilation_traits_generic_interface.f90`.

### Type names as procedure designators

A type name can be an actual argument associated with a dummy procedure, or
the target of a procedure-pointer assignment (DI extension E3). It then
designates a procedure that constructs the type, the counterpart of Swift's
`DoubleLogger.init`:

```fortran
call cont%register1{IClient}(Client)   ! Client's initializer
p => Logger                            ! the same, as a pointer target
n = use_counter(Counter)               ! Counter(), the structure constructor
```

The dummy procedure or pointer must have an explicit interface, which
determines the procedure designated (`designate_type`):

1. The type's initializer whose interface matches: an `initial ::` binding
   in the type or an implements block, or a specific of a standard generic
   interface with the type's name, both of which are specifics of the
   `~Type` generic. "Matches" is the exact match of characteristics of an
   actual procedure (`bind_type_parameters_from_procedure`, previous
   section), so when the interface mentions generic parameters, such as
   `procedure(ctor1{T1,U})`, it is that inference succeeds, given the
   parameters that the other arguments and the explicit type arguments
   bind. More than one match is ambiguous. The initializer may be private:
   the designation depends only on the accessibility of the type name.
2. Otherwise the structure constructor, if the reference `T(a1, ..., an)`,
   with as many positional component values as the interface has dummy
   arguments, would be valid here (`type_designator_inadmissible`): the
   first `n` components are accessible and not pointers, and every other
   one has default initialization or is allocatable, even if it is private.
   The type is not abstract and has no type parameters. A function
   `__ctor_<type>_<n>` is synthesized: its dummy arguments are
   `intent(in)` and have the declared type, kind and rank of the components
   (assumed shape for an array, assumed length for a character of
   nonconstant length), its result is a scalar of the type, and its body is
   `res = T(a1, ..., an)`, built like that reference
   (`create_DerivedTypeConstructor`), so omitted components get their
   default values or stay unallocated. It must also match the interface. It
   is a private procedure of the program unit that designates it (the
   module, program or external procedure, or the procedure declaring the
   type), created once per unit, type and `n`, so it lives for the whole
   execution and a separately compiled module's `.mod` file never changes.

Otherwise the reference is an error that names the type, the dummy or
pointer and the reason, for example "type name 'secret' does not designate a
procedure for dummy procedure 'f': no initializer of 'secret' matches its
interface, and the structure constructor 'secret(...)' with 0 component
values is not valid here: component 'n' is private and has no default
initialization". A generic type needs its type arguments, `Box{real}`.

A type name is recognized as an actual argument of a specific procedure,
also a type-bound one with or without a passed object, positionally or by
keyword, as the target of `p => T` and `obj%p => T`, and as the value of a
procedure-pointer component in a structure constructor, `Holder(make=T)`.
For a specific procedure the dummy is known when the argument is visited,
and the designated procedure replaces it. For a generic procedure the
argument is a placeholder, a `Var` of the type's symbol, which
`infer_template_type_substitutions_from_call` replaces after the other
arguments have bound their parameters, so the designated procedure then
binds the parameters that its interface mentions:

```fortran
subroutine register1{Trait :: P, Trait :: T1, P :: U}(self, ctor, a)
    procedure(ctor1{T1,U}) :: ctor
    ...
call reg%register1{IClient}(Client, lg)   ! T1 = ILogger, U = Client
```

No standard program changes meaning: a type name was never a valid actual
argument. A type name associated with a data dummy, an argument of a
generic interface whose specifics are all non-generic and an initial
procedure target (`procedure(mk), pointer :: p => T`) are errors. As an
argument of a generic interface with generic specifics, each generic
specific designates it for its own dummy (next section). Generic
initializers (E8) are not designated yet: a type name designates one of its
non-generic initializers that matches, and otherwise, when the type has
generic initializers, the reference is an error rather than a designation of
the structure constructor, whose admissibility depends on them.

See `integration_tests/traits_type_designator_01.f90` and the diagnostics in
`tests/errors/continue_compilation_traits_type_designator.f90`.

### Overloading of generic procedures

A generic interface or a generic binding can have generic specific
procedures, alongside non-generic ones (DI extension E6):

```fortran
type :: Container
    ...
contains
    generic   :: register => register0, register1, register2
    procedure :: register0, register1, register2
end type Container

interface norm
    module procedure norm_generic   ! norm_generic{INumeric :: T}(x)
    module procedure norm_real64    ! a specialization for real(real64)
end interface norm

call cont%register{IClient}(Client)   ! register1{IClient, ILogger, Client}
x = norm(v)                           ! norm_real64 for real(real64)
y = norm{real(8)}(v)                  ! norm_generic{real(8)}
```

In the ASR, a `GenericProcedure` lists the `Template` of a generic specific
(`ASRUtils::is_generic_specific`), or, for a generic binding, the
`StructMethodDeclaration` bound to it. `select_generic_procedure` never
matches a generic specific: `handle_trait_call` resolves a reference to such
a generic (`select_overloaded_specific`), for a function or a subroutine,
with or without explicit type arguments, keywords and type names:

1. Without explicit type arguments, the non-generic specifics are tried by
   the standard rules. If one matches, the reference is resolved as an
   ordinary generic reference. A type name as an argument is never accepted
   by a non-generic specific.
2. Otherwise each generic specific is tried. It is *viable* if its leading
   parameters admit the explicit type arguments, inference, also through
   dummy procedures (E4) and type names (E3), determines the other
   parameters, and its constraints, also conformance constraints `P :: U`
   (E2), hold. The arguments are visited for each specific as a trial whose
   diagnostics, statements and scope changes are discarded
   (`trait_trial`). The viable specific is then referenced as if it had been
   named, and instantiated.
3. If no specific is viable, the error lists each specific and why it fails:

   ```
   no specific procedure of generic 'register' accepts this reference:
       register0: type 'printer' does not implement trait 'ilogger', as required for generic parameter 'u' of 'register0'
       register1: type name 'printer' does not designate a procedure for dummy procedure 'ctor': the structure constructor 'printer(...)' with 1 component value is not valid here: the interface has 1 dummy argument, but the type has 0 components
   ```

**Initializers before structure constructors (a deviation, pending a
decision in the extension).** The extension's resolution rule (Sect. 3.7)
never ranks generic specifics: it assumes that the declaration rule leaves
at most one viable. A type name as an actual argument (E3) breaks that
assumption. `register0`, `register1` and `register2` are distinguishable by
the arity of `ctor`'s interface, but for `call
cont%register{ILogger}(DoubleLogger)` two of them are viable by the rules of
E3: `register2`, whose `ctor2{T1,T2,U}` matches `DoubleLogger`'s initializer,
and `register0`, whose `ctor0{U}` no initializer matches, so that the type
name designates the structure constructor `DoubleLogger()`, valid outside its
module because both components are allocatable. Sect. 4.8 of the extension
nevertheless selects `register2` alone. The prototype therefore adds a
tie-break: **among the viable generic specifics, those for which every type
name in the actual arguments designates an initializer are preferred over
those for which some type name designates a structure constructor.** This
extends E3's preference of an initializer over the structure constructor,
from the interfaces of one dummy procedure to the specifics of a generic
(`select_overloaded_specific`, which counts the structure constructors a
trial designates in `type_designator_constructor_uses`). Viable specifics
that remain after it are reported as an ambiguous reference. Without it,
`register{ILogger}(DoubleLogger)` and `register{IClient}(Client)` of the
container's main program (`traits_di_container_01`) would be ambiguous.

**Declaration rule.** When the generic is declared
(`check_generic_specifics_distinguishable`, for interfaces and type-bound
generic bindings), every two generic specifics must be distinguishable by
F2023 15.4.3.4.5: by their passed-object dummies, or by a nonoptional dummy
argument that disambiguates by position together with one, no earlier, that
disambiguates by name. With two extensions:

- A dummy argument whose type is a generic parameter is a wildcard over its
  constraint. A type-set parameter ranges over its members, so
  `{IInteger :: T}` and `{IReal :: T}` are distinguishable. Any other
  parameter, constrained by traits or unconstrained, and a trait object
  `class(T1)` are conservatively taken to range over every type, intrinsic or
  derived, so they are distinguishable from another dummy only by rank, or by
  being a procedure rather than a data object.
- Two dummy procedures are distinguishable if one is a function and the other
  a subroutine, if their interfaces have different numbers of nonoptional
  dummy arguments, or if some corresponding dummy arguments, or their
  results, are distinguishable. `register0`, `register1` and `register2`
  are distinguishable by the arity of `ctor`'s interface.

A non-generic specific may overlap a generic one, since resolution prefers
it, and two non-generic specifics are not checked, as before. Generic
specifics distinguishable only by the count rule (2) of 15.4.3.4.5 are
reported; the check is made where a generic binding is declared, not when an
extending type merges it with its parent's.

When a trial designates a structure constructor for a type name, its
procedure `__ctor_<type>_<n>` is created even if that specific is not
selected; it is a private procedure of the unit and is otherwise unused.

See `integration_tests/traits_generic_overload_01.f90` and the diagnostics in
`tests/errors/continue_compilation_traits_generic_overload.f90`; the
container of the extension in "The DI container (Extensions Sect. 4)".

#### Overloaded generic messages in traits

A trait may declare several generic messages of one name, the contract of a
generic binding such as the container's `register`:

```fortran
abstract interface :: IContainer
    subroutine register{Trait :: P, P :: U}(self, ctor)
        type(itself), pass, intent(inout) :: self
        procedure(ctor0{U})               :: ctor
    end subroutine register
    subroutine register{Trait :: P, Trait :: T1, P :: U}(self, ctor)
        type(itself), pass, intent(inout) :: self
        procedure(ctor1{T1,U})            :: ctor
    end subroutine register
end interface

type, sealed, implements(IContainer) :: Container
    ...
contains
    generic   :: register => register0, register1
    procedure :: register0, register1
end type Container

subroutine setup{IContainer :: C}(cont)
    type(C), intent(inout) :: cont
    call cont%register{IClient}(make_client)   ! the first message
    call cont%register{ILogger}(make_logger)   ! the second message
end subroutine setup
```

- **Declaration.** Every overload must be a generic message; overloading a
  non-generic message is not implemented yet. The overloads of a name are
  all functions or all subroutines, and each two must be distinguishable by
  the declaration rule above, with the receivers as passed-object dummies
  (`check_trait_message_overloads`). Each overload is a member of the trait
  under a unique key with no meaning, and the trait's `overloads` record the
  name they declare and their members (ASR `trait_overload`);
  `ASRUtils::trait_message_name` returns a member's declared name, which
  diagnostics use.
- **Combination.** Messages of one name of a trait and its parents, of the
  traits that a type adopts, or of the traits that constrain one generic
  parameter, are one requirement when their signatures and receivers
  correspond (`ASRUtils::trait_messages_correspond`), whatever the order and
  the parameter names of their declarations. Generic messages that do not
  correspond are overloads of each other, so a trait may declare a subset
  of another's overloads or add an overload to an inherited message; they
  must be distinguishable as the overloads of one trait
  (`combine_trait_messages`), else, for example:

  ```
  the generic messages 'register{p, u}' of trait 'iin' and 'register{p, u}' of trait 'iinout' neither correspond (their receivers have intent(in) and intent(inout)) nor are distinguishable overloads: some types that their generic parameters admit make a reference match both
  ```
- **Conformance.** A type implements each overload with exactly one specific
  of its binding of that name, normally a generic binding, whose specific
  corresponds to the message by the rules of "Generic messages"
  (`select_trait_message_specific`, with `trait_generic_correspondence`), in
  any order of the specifics. A binding of a non-overloaded message may also
  be a generic binding. The conformance is checked before the type's generic
  bindings are created (`add_generic_class_procedures`), so the specifics
  are those that the binding will have (`effective_generic_binding`): the
  parent's, each overridden by the type's binding of its name, then the
  type's own pending specifics. A missing or mismatching overload is
  reported with the reason of each specific, and two specifics that both
  correspond to an overload as an ambiguous implementation:

  ```
  type 'container' does not implement the overloaded generic message 'register{p, t1, u}' of trait 'icontainer': no specific of its binding 'register' matches it
      register0: generic contract does not match trait method 'register': generic type parameter counts differ
  ```

  An overloaded message cannot be bound in an `implements` block; it is
  implemented by the type's generic binding. An `implements` statement of the
  unit that declares a concrete type can declare that generic binding, as in
  the container's `implements IContainer :: Container` with
  `generic :: register => register0, register1, register2`
  (`bind_implements_type_bindings`): its `generic` binding of a message name
  and the procedure bindings whose names are all specifics of its generic
  bindings, and none a message, are bindings of the type, not witnesses
  (`traits_implements_generic_01`).
- **Calls on the type** go through the type's generic binding (E6), not
  through the conformance's bindings, whenever the type's binding of the
  name is a generic binding: `call r%add(5)` selects a non-generic specific
  `add_int` also when another specific of the binding implements a message
  `add`. A binding of an `implements` block that is not a specific of the
  generic binding (`generic_binding_specific`, which resolves each specific
  by its name through the type, so that overrides count) is one generic
  with it (E6, `implements_block_generic`): the generic binding's specifics
  and a binding of the block's procedure with its passed object.
  - Its declaration rule is checked once, where the implements block is
    completed (`check_implements_block_binding_distinguishable`): the
    block's binding and each specific must be distinguishable
    (`generic_procedures_distinguishable`), unless one is a generic
    procedure and the other is not. The check covers the generic binding
    of the type that the block names, also inherited; an extension that
    declares its own generic binding of the name later is not checked
    against the block. For example, `other(self)` in a block and a specific
    `serve_n(self, n)` with an optional `n`:

    ```
    the binding 'other' of the message 'serve' of trait 'iclient' in an implements block is not distinguishable from the specific 'serve_n' of the generic binding 'serve' of type 'client', with which it is one generic: some reference matches both
    ```
  - A reference is resolved by the rules of E6 (`select_overloaded_specific`):
    the non-generic specifics by the standard rules of type, kind and rank,
    so that a non-generic binding beats a generic one wherever it is bound,
    then the generic ones (`select_generic_candidate`). `c%serve()` calls the
    block's `other` and `c%serve(2)` the specific `serve_n`; with `other(self,
    x(:))`, `c%serve([1, 2])` calls `other`. A reference that none accepts
    lists every candidate:

    ```
    no specific procedure of generic 'serve' accepts this reference:
        serve_n: its dummy arguments do not match the actual arguments
        other (implements block of trait 'iclient'): its dummy arguments do not match the actual arguments
    ```
  - This holds for every receiver, a variable, a component or an array
    element (`resolved_trait_receiver`). Each reference is resolved once
    (`overloaded_selections`), so the cost of nested references such as
    `c%serve(c%serve(...))` grows with their number, not exponentially.

  A call of an implements-block binding checks the rank of each actual
  argument against its dummy argument (`check_trait_binding_ranks`): a
  scalar other than an array element passed to an array dummy argument is
  reported as "rank mismatch in argument `x`: the dummy argument is an
  array of rank 1 but the actual argument is a scalar".
- **Calls through a generic parameter** that the traits constrain select the
  overload by the resolution rule above (`select_overloaded_trait_message`,
  which uses `select_generic_candidate` as the resolution of generic
  bindings and generic interfaces does): each overload, corresponding
  messages of several traits once, is tried as a trial with the explicit
  type arguments, inference, also through dummy procedures and type names,
  and its constraints; the tie-break for type names applies as well. Each
  overload has its own generic requirement, and each instance binds it to
  the specific that the type's conformance selected.
- **Trait objects.** A trait with overloaded messages has a runtime contract
  when every overload's signature is admitted by the slot surface: each
  distinguishable overload occupies its own slot, while corresponding
  messages across inherited traits share one slot family. A call through a
  trait object selects the overload statically (`select_overloaded_trait_message`)
  and dispatches through that slot. If any overload is outside the runtime
  slot surface, the trait has no runtime contract and declaring a trait object
  of it is diagnosed, "calling the overloaded generic message '...' of trait
  '...' through trait objects is not implemented yet".

See `integration_tests/traits_generic_overload_02.f90` to
`integration_tests/traits_generic_overload_05.f90`,
`integration_tests/traits_overloaded_trait_object_01.f90`,
`integration_tests/traits_overloaded_trait_object_02.f90`, and the diagnostics
in `tests/errors/continue_compilation_traits_overloaded_messages.f90`.

### Generic initializers

An initializer, a procedure bound to a type with `initial ::` in the type or
in an implements statement, may have generic parameters of its own (DI
extension E8), and generic and non-generic initializers can overload the
type's constructor together (E9):

```fortran
type :: Factory
    private
    character(:), allocatable :: kind
contains
    initial :: init0, init1, init2
end type Factory

function init1{Trait :: T1, U}(ctor) result(self)
    procedure(ctor1{T1,U}) :: ctor
    type(Factory) :: self
    self%kind = type_name{U}() // "(" // type_name{T1}() // ")"
end function init1

f = Factory(make_client)   ! init1{ILogger, Client}
```

The type is not generic; its initializers' parameters are independent of
it. They are inferred only, from the actual arguments, also through dummy
procedures (E4) and type names (E3): braces after a type name give the
type's arguments, so `Num{real}(1.5)` is an error for a type `Num` that is
not generic. The result is the type, and the constraints of the
initializer's parameters, also conformance constraints, are checked at the
reference.

In the ASR nothing is new: the `~Type` generic that overloads the
constructor lists the `Template` of a generic initializer like any generic
specific of a generic interface (previous section).
`check_type_initializers` accepts it, and `type_initializers`, the
initializers that can bind an initializer requirement of a trait, leaves it
out. A reference `T(args)` of a type that is not generic whose initializers
include generic ones is resolved by `handle_generic_initializer_call`,
through `select_overloaded_specific`:

1. The non-generic initializers are tried by the standard rules. If one
   matches, it is called.
2. Otherwise each generic initializer is tried as a trial; the one viable
   generic initializer is instantiated and called. A non-generic initializer
   may overlap a generic one, so `Num(3)` calls `num_from_int(x)` and
   `Num(2.5)` calls `num_from{INumeric :: T}(x)`.
3. Otherwise the reference is to the structure constructor, if it is valid
   here (also a trial). If it is not, the error lists each initializer and
   the structure constructor with the reason it fails:

   ```
   no initializer of type 'factory' accepts this reference, nor does its structure constructor:
       init0: ...
       init1: ...
       structure constructor: ...
   ```

The declaration rule of the previous section applies to `~Type`: its generic
initializers must be pairwise distinguishable, with generic parameters as
wildcards and dummy procedures distinguished by their interfaces, so
`Factory`'s `init0`, `init1` and `init2` are distinguishable by the arity of
`ctor`'s interface.

Inside a generic procedure, a dummy procedure whose interface is an instance
with the procedure's own parameters, such as `procedure(ctor1{T1,U}) ::
ctor` of `register1{Trait :: P, Trait :: T1, P :: U}`, selects and binds a
generic initializer like a concrete procedure: `Factory(ctor)` selects
`init1` and binds its parameters to `register1`'s `T1` and `U`, and each
instance of `register1` instantiates `init1` for its own arguments. So
`call cont%register{IClient}(Client)` resolves `register` to `register1`
(E6), designates `Client`'s initializer (E3), infers `T1 = ILogger` and
`U = Client` (E4), and its instance selects `init1{ILogger, Client}` (E8,
E9), as in Sect. 4.8 of the extension.

A generic initializer is a generic procedure, so its body can construct a
generic type from its own parameters: `self%box = Factory1(ctor)` in
`init1{Trait :: T1, U}` creates the symbolic instance `factory1{t1,u}` (see
"Trait parameters and procedure components of generic types"), and each
instance of `init1`, which `instantiate_trait_signature` specializes like
any generic procedure, replaces it with the instance of its arguments, also
when `init1` is itself instantiated for the forwarded parameters of
`register1` and then for each instance of `register1`.
`integration_tests/traits_generic_factory_04.f90` is the `Factory` of
Sect. 4.4 of the extension with such a container.

Not implemented yet: generic initializers of a generic type, which inherit
the type's parameters and declare none of their own (see "Generic derived
types"), the designation of a generic initializer by a type name (E3 with
inference of the initializer's parameters against the dummy's
interface).

See `integration_tests/traits_generic_init_01.f90` and the diagnostics in
`tests/errors/continue_compilation_traits_generic_init.f90`.

### Explicit procedure values

Without an ordinary actual-argument list, braces select a procedure itself,
not a call or a function result:

```fortran
procedure(sum_real64), pointer :: dsum
dsum => numeric_sum{real(real64)}
```

All generic type arguments must be explicit. The same checked constraints,
kind resolution, specialization cache, and queued body instantiation used by
ordinary generic calls apply, including renamed imports and private recursive
helpers in separately compiled modules. Association then uses the ordinary
procedure pointer's explicit interface; incompatible argument/result types,
ranks, intents, optionality, `VALUE`, or required purity are diagnosed.

A callable alias can be local to an `ASSOCIATE` construct:

```fortran
associate(ssum => numeric_sum{real(real32)})
    total = ssum([1., 2., 3.])
end associate
```

The generic's constraint must admit `real(real32)` for this example.
The alias is not a definable procedure pointer. Taking a procedure value does
not execute it. `GenericProcedureValue` preserves the source distinction in
the AST; semantics specializes through the existing template machinery and
produces an ordinary procedure `Var`, without a new backend ABI.

`traits_procedure_value_01` and its standard-Fortran oracle cover values,
pointer association, callable aliases, and dummy procedures;
`traits_procedure_value_02` covers renamed, separately compiled generics.
The byte-preserved paper `functional1.f90` and `functional2.f90` fixtures live
in `integration_tests/traits_paper_functional/`, with provenance and known
paper qualifications beside them. Their driver supplies both original stdin
choices and checks integer `3` and real `3.0` in normal and fast modes.
Each fixture has private module output, preserving the authors' shared module
name without parallel-build collisions. These extension fixtures are not
claimed to compile with GFortran.
`traits_paper_manual_values.f90` also includes the paper's summation definition
and manual-procedure example byte for byte. Its separately recorded context
declares `INumeric` as `integer | real(real32) | real(real64)`, so the original
real32 `ASSOCIATE` alias and real64 pointer both remain intact. This context is
independent of either functional program's private constraint.

The paper's 35 core inline listings are accounted for in
`integration_tests/traits_paper_inline/provenance.json`. Each fixture is the
listing byte for byte, or with recorded adaptations (completed ellipses,
explicit trait imports, approved errata and initialization, and the TD-36
explicit receivers) whose reversal reproduces the listing's hash.
`traits_paper_inline.py` checks this record in the normal and fast
`test_paper_inline` CTests: declarations are compiled to verified ASR and
objects, and programs are run and checked. All 35 are accepted: the driver
checks 33, and inline-25 and inline-28 remain accepted by
`traits_paper_manual_values.f90`. A listing that needed a missing feature would
be reported with its blocker instead of being compiled. The self-checking
programs are also `traits_paper_inline_NN` integration tests.

## Generic messages

A trait message may use the same constrained generic-procedure syntax:

```fortran
abstract interface :: IAlgorithm
    function apply{IValue :: T}(self, object) result(r)
        type(itself), intent(in), pass :: self
        type(T), intent(in) :: object
        integer :: r
    end function
end interface
```

Its implementation must also be universally generic. Corresponding binders may
have different names, but must have nominally equivalent constraints; accepting
only a concrete type or a stricter child trait does not implement this promise.
Binder positions remain distinct even when their constraints are identical.
The implementation body is checked at definition time, including when unused.

Direct concrete `object%apply(value)` and `object%apply{ValueType}(value)` calls
reuse ordinary static generic specialization. A message with a receiver is
bound with a named passed-object argument, which need not be the first dummy,
and a receiverless message with `nopass`.
See `integration_tests/traits_generic_method_01.f90` for alpha-renamed,
inherited/coalesced generic messages and static calls to the same implementation.

The receiver may also be a component, a nested component or an array element,
for example `holder%adder%sum(x)` or `holders(i)%adder%sum{real(real64)}(x)`.
The designator is resolved once, so a subscript with side effects is evaluated
once for a passed-object binding, and the call is specialized statically
through the conformance of the designated value's declared type. A conformance
declared in an `implements` block, without a type-bound procedure, is reached in
the same way. An ordinary type-bound procedure that is not bound to a generic
procedure keeps its ordinary dispatch, including dynamic dispatch through a
polymorphic component. See `integration_tests/traits_generic_binding_04.f90`.

A type-bound procedure bound to a generic procedure is called in the same way
when it implements no trait message, also in a type that adopts no trait: the
call is a static specialization of the bound procedure, checked against that
procedure's own constraints, through any of these receivers. A `CLASS(...)`
receiver whose declared type has member slots for the binding dispatches
through them instead (see "Overriding generic bindings"). Its argument list
omits the passed-object dummy argument.
See `integration_tests/traits_generic_binding_05.f90`. A Fortran `GENERIC`
binding can have generic specific procedures; see "Overloading of generic
procedures".

### Generic messages through a constrained type parameter

A type parameter can be constrained by a trait with generic messages:

```fortran
function twice_sum{ISum :: Adder, INumeric :: Elem}(a, x) result(s)
    type(Adder), intent(in) :: a
    type(Elem),  intent(in) :: x(:)
    type(Elem)              :: s
    s = a%sum(x) + a%sum{Elem}(x)
end function twice_sum
```

The method's own type parameters are inferred from the actual arguments or
given explicitly, by position or by the message's binder names (`a%sum{T=Elem}`).
They may be the generic procedure's own type parameters, as here, or concrete
types (`a%sum{integer}(n)`). Each use is checked at the definition against the
message's own constraints, whether or not the generic procedure is ever
instantiated: a concrete argument must belong to a type set or have a visible
nominal implementation, and a forwarded type parameter's declared constraints
must imply the message's. The nominal implementation visible where a concrete
argument is checked, also through a procedure- or `BLOCK`-local `USE`, is the
one every instantiation uses: a client needs no conformance of that type and
cannot replace it with its own. This includes the runtime view formed when the
generic implementation passes the argument on to a generic method of a runtime
trait object. The same concrete argument checked in two
scopes with different implementations uses each where it was checked. A
forwarded type parameter instead uses the implementation its caller selects.
The type parameter's name may coincide with the
message's binder names. Calls through an array element of the type parameter
are supported; a non-elemental message still requires a scalar receiver.

Instantiation is static. `twice_sum(SimpleSum(), xi)` specializes the selected
conformance's generic implementation for `integer` and calls it through a
static adapter with the binding's `nopass` or passed-object convention; no
runtime view is formed. A generic procedure can forward its constrained type
parameters to another one, recursively or mutually recursively, and separately
compiled generic procedures, conformances and clients work together. See
`integration_tests/traits_generic_requirement_01.f90` (with its standard-Fortran
oracle), `traits_generic_requirement_02.f90`, the separately compiled
`traits_generic_requirement_03.f90`, and `traits_generic_requirement_04.f90`
to `traits_generic_requirement_06.f90` for implementations selected at the
definition, which `traits_generic_requirement_07.f90` and
`traits_generic_requirement_08.f90` also check for runtime views.

A generic message whose own type parameter is constrained by a trait that has
generic messages, such a call in a specification expression, and a call whose
type arguments mix concrete types and forwarded type parameters are not
implemented yet.

### Open-world runtime generic methods

The LLVM backend supports a bounded, genuinely open-world generic-method ABI:
scalar, read-only `type(T), intent(in)` arguments constrained by a universal
nominal trait, and an ordinary scalar integer result. Additional ordinary scalar
arguments use the existing runtime-message rules. For example:

```fortran
function invoke{IValue :: T}(algorithm, object) result(r)
    class(IAlgorithm), intent(in) :: algorithm
    type(T), intent(in) :: object
    integer :: r
    r = algorithm%apply(object)
end function
```

Both inferred calls and `algorithm%apply{T}(object)` are supported. The generic
consumer can be checked and serialized before any concrete `T` exists. Its late
concrete callers reuse the existing static instantiator, including inferred and
explicit forwarding through other generic functions.

The provider is compiled once. Its selected runtime slot calls a reusable
erased entry, **not** a specialization of the provider body generated by the
client. Each generic argument supplies an independently selected borrowed view:
original concrete identity, original payload address, concrete lifecycle
metadata, and the constraint's operation slots. The erased body invokes these
supplied operations without knowing the argument's size, fields, or concrete
declaration. The view owns neither the payload nor a copy of it.

Provider selection and argument conformance selection are independent.
A receiverless message bound with `nopass` has no receiver argument, but its
provider is still selected dynamically. A receiver may have any name, position
and INTENT, and so may the passed object of its implementation; the generic
arguments stay read-only. Generic slots compose with existing named parent
and anonymous `class(A+B)` views and their verified projection maps; neither
provider state nor the generic argument is assumed to be receiver zero.

There is one definition-time-checked `Template`/`TraitConstraint` body. Known
concrete substitutions feed static calls. Explicit borrowed-view and operation
substitutions feed `TraitErasure` through the **same**
`instantiate_symbol`/`instantiate_body` machinery. `TraitDeferredPack` retains a
scoped nominal proof while a forwarding consumer is still generic. Instantiation
turns it into a checked concrete `TraitPack` with the runtime witness of the
conformance selected for its binder's static constraints, another scoped
deferred pack, or a
verified projection of an already-erased argument. LLVM only lowers the
resulting explicit descriptors and calls.
Ordinary `BLOCK` scopes use that same instantiator for static and erased
entries, retaining scoped locals, host references, dependencies and cleanup on
normal completion, `EXIT` and `RETURN`.
Deferred conformance evidence is collected through nested `BLOCK` and
`ASSOCIATE` bodies before specializing generic runtime calls.
Erasure verification validates both procedure declarations before comparing
their signatures, including argument-symbol kinds, independently of symbol
visitation order and compiler assertions.

This compiler-private ABI is for the same supported build/toolchain/target; it
is not a cross-compiler, cross-version, or independently loaded plugin ABI.
There is no type registration cache, finite list of eligible concrete types,
fake common concrete type, LTO/JIT specialization, or provider rebuild.

The current erased subset deliberately excludes:

- Provider conformances outside module scope: a local closure ABI is not
  implemented by this separate-provider prototype. Such a conformance, for
  example of a main-program type, has no runtime witness and no entries; its
  static calls are unaffected, and a runtime view of it is diagnosed where the
  view is formed.
- Generic arrays, pointer/allocatable generic dummies, optional/VALUE/TARGET/volatile generic
  arguments, mutable generic dummies, local `T` storage and `T`-valued results.
  Borrowing an existing scalar actual does not supply those ownership semantics.
  The same storage checks apply to helpers reached by erased instantiation, not
  just the public method's own declarations, and descend into nested `BLOCK`
  and `ASSOCIATE` scopes.
- Independent multi-trait constraints on one erased binder. A binder must
  normalize to one runtime-admissible nominal trait; named children and redundant
  ancestor constraints retain their nominal meaning. This does **not** limit
  combinations of the algorithm's runtime view.
- Generic messages inside another generic type parameter's constraint,
  constraints by traits with associated types and unrestricted generic
  results.
- Finite intrinsic type sets as a replacement for the universal nominal domain.
  Binders constrained only by type sets use closed member slots instead (see
  below); a message mixing both kinds of binder is not implemented.

Unsupported forms are diagnosed, not silently interpreted as read-only views.
Runtime generic execution is LLVM-only. Static-only metadata does not force
runtime support from C or executable Fortran output. Fortran inspection prints
generic-message and erased-entry provenance as comments; binary, module and
named/positional ASR text preserve the actual checked bodies and proofs.

The native `traits_runtime_factory_01.py --generic` gate stages only public
contracts and providers first, freezes the archive/object/public contracts, and
physically hides provider sources and private modules. It compiles the generic
forwarder before introducing late types. All subsequent compilation, inspection,
link and execution boundaries recheck artifact hashes. Provider symbols and
ASR/LLVM prove one erased entry per implementation; client ASR/LLVM must not
contain provider names or bodies.

The unchanged original five-file test checks 47/174. The late-layout and
distinct-nominal-type matrix also checks 84/248, untouched padding/payloads and
zero argument finalizations. The same frozen archive handles the generic
forwarding matrix, in both provider-selection orders, normal/fast/leak modes.
`traits_runtime_generic_02.f90` additionally checks non-first PASS, static and
erased helper reuse, child-constrained forwarding, combinations/projections, and
exact original argument/provider payload addresses.
`traits_runtime_generic_04` checks two independently alpha-renamed binders with
different argument layouts and an integer(8) result, including preserved casts
through both static and erased instantiation.
`traits_runtime_generic_03` erases an imported, renamed checked implementation
whose generic helper was already serialized. `traits_generic_method_02` checks
that unused generic declarations and erasure metadata remain harmless to C,
executable Fortran and WASM lowering; it does not claim generic runtime support
on those backends.

### Closed numeric runtime generic methods

A runtime generic message whose binders are all constrained by finite type-set
traits uses closed member slots instead of erasure:

```fortran
abstract interface :: INumeric
    integer | real(real64)
end interface INumeric

abstract interface :: ISum
    function sum{INumeric :: T}(self, x) result(s)
        type(itself), intent(in), pass :: self
        type(T), intent(in) :: x(:)
        type(T) :: s
    end function sum
end interface ISum
```

The type argument is still chosen at compile time and only the provider behind
`class(ISum)` is dynamic. The contract therefore has one slot per member tuple
of the trait declaration: binders in declaration order, members in the type
set's declared order, here `sum` at `integer(4)` and at `real(8)`. The members
come only from the type-set trait every party imports, never from visible
conformances or client types. Each slot's interface is the message signature
instantiated at its members, so arguments are ordinary assumed-shape `T`
element arrays passed by descriptor reference (including empty, strided,
reversed and other noncontiguous sections) and results are ordinary scalar
values of the member type. The slots share their callable's origins and carry
the tuple in `trait_slot.type_arguments`; projections and combinations match
both.

Each conforming provider fills every member slot with a typed adapter that
calls its own member entry: a `TraitErasure` whose parameters record the
member, holding the same definition-time-checked template body instantiated by
the shared `instantiate_symbol`/`instantiate_body` engine at that member, with
the type set's checked member witnesses for `+`, `/`, `T(...)` and other
operations. Entries are created with the provider's witnesses, registered as
their scope's specializations before any body is copied, and reused by
self-recursion; they are concrete code, so local `T` storage and arrays are
ordinary values. Clients never instantiate a provider body: they select the
member slot from the concrete argument types, or from an explicit
`obj%sum{real(real64)}(x)` argument, and dispatch dynamically through the view.
As for erased entries, only a module provider owns member entries. A
conformance outside module scope, such as a main-program type adopting `ISum`,
keeps its static calls but has no runtime witness, so a `class(ISum)` view of it
is diagnosed as not implemented where the view is formed.

Inside a generic definition whose own binder has the same type-set trait, a
runtime call keeps the member open as `TraitDeferredCall`. The same template
instantiator turns it into the `TraitFunctionCall` of the substituted member's
slot when a provider entry or a client's static specialization is created, or
forwards it to an enclosing binder. Both static calls on concrete receivers and
recursive or forwarded calls through trait components therefore keep their
existing semantics. The paper's `mixed.f90`, with its recorded TD-36
receivers, runs this way, including
`initial` constructors that borrow constructor values or concrete function
results as `class(ISum)` arguments for the duration of the call.

Calls to a member slot cannot change argument association: a witness adapter
keeps calling the descriptor version of its implementation rather than a
by-data specialization, so a noncontiguous actual is not copied. Distinct
member entries of one provider module receive distinct linkage names for their
selected type-set witnesses.

The closed domain is exactly `type_arguments` of the verified contract.
Adding a member changes the trait and requires recompiling its dependents, as
the proposal accepts for type sets; a stale separately compiled provider is
diagnosed rather than specialized by a client. Unsupported forms remain
diagnosed as not implemented: messages mixing closed and open binders, generic
subroutine messages, and member signatures outside the runtime slot surface
(scalar arguments, read-only assumed-shape numeric, logical or constant-length
character arrays, and scalar integer, real, complex, logical or
constant-length character results). A kind wildcard contributes one slot per
supported kind, so a message over `integer(*) | real(*) | complex(*)` has nine
slots. These slots enumerate the member tuples of a type set, which the
unbounded lengths of a character length wildcard do not allow, so a view of a
message over a set with one is diagnosed as not implemented: a temporary limit
of this implementation, kept for now by the maintainer's choice (TD-34).
`class(INumeric)` remains invalid: a type-set trait is not a runtime view.

A complex result crosses a slot with the platform's convention for the results
of ordinary complex functions: the provider's adapter returns it as any
function does, and the call through the slot converts it back exactly as an
ordinary call does (`CreateCallUtil` and
`LLVMUtils::complex_function_return_abi_to_internal`), including the hidden
result argument of `complex(8)` on Windows.

A character result crosses a slot like the result of an ordinary character
function: the `subroutine_from_function` pass makes it the last argument of
the slot's interface, of the witness adapters and provider entries that fill
the slot and of every call through it, which becomes a `TraitSubroutineCall`
passing a variable for the result. Character member arguments and results get
hidden lengths from `string_length_arguments` as any other character dummy
does. The verifier compares a lowered slot, member entry or binding with its
message's declared arguments and result.

`traits_runtime_numeric_01` covers first and named non-first passed objects,
a receiverless ordinary message bound with `nopass`, static recursion inside
an entry, lengths 0 through 9, strided, reversed and 2-D
sections, inferred and explicit type arguments, a generic consumer and an
ordinary runtime array contiguity probe with its ordinary-call control.
`traits_runtime_numeric_02` reproduces the `mixed.f90` structure with nested
pairwise providers, a scaled leaf, exact recursive leaf counts and owner
copies. `traits_runtime_numeric_03` loads a separately compiled provider of a
two-binder message (one slot per member pair), ordinary runtime messages with
complex 2-D, lower-bound and real arrays and real and logical results, and
generic procedures borrowing constructor values and function results, and
binds its receiverless `sum` with `nopass`.
`traits_runtime_numeric_04` is a user's averaging program over
`integer | real | complex` with both simple and recursive pairwise generic
providers, whose `class(IAverager)` view returns default complex averages.
`traits_runtime_numeric_separate_02` returns `complex(real32)` and
`complex(real64)` results through member slots and ordinary messages of
separately compiled modules, with nopass, first and non-first passed objects,
keyword arguments and sections. The native
`traits_runtime_numeric_separate_01.py` gate compiles and freezes the provider
first, hides its sources and modules, and checks that the contract-only
consumer and late driver contain no provider names, entries or witnesses while
reaching every member in both selection orders; its `--case complex` does so
for the `integer | complex(real32) | complex(real64)` providers of
`traits_runtime_numeric_separate_02`, and its `--case character` for the
`character(len=3) | character(len=5)` providers and ordinary messages with
character results of `traits_runtime_character_separate_01`.
Standard-Fortran oracles with matching check counts accompany the first two
tests, `traits_runtime_numeric_04` and the gate.

### Open protocol runtime generic methods

The paper's `ocp.f90` keeps the numeric domain open: `INumeric` is a nominal
protocol whose requirements are an initializer and operators of
`type(itself)`, and any module can add a conformance later.

```fortran
abstract interface :: INumeric
    initial(n)
        integer, intent(in) :: n
    end initial
    function operator(+)(lhs, rhs) result(res)
        type(itself), intent(in) :: lhs, rhs
        type(itself) :: res
    end function operator(+)
end interface INumeric

abstract interface :: ISum
    function sum{INumeric :: T}(self, x) result(s)
        type(itself), intent(in), pass :: self
        type(T), intent(in) :: x(:)
        type(T) :: s
    end function sum
end interface ISum
```

Such a protocol is not a runtime view, since it has operator requirements:
`class(INumeric)` is diagnosed. Instead, a binder of a runtime generic message
constrained by exactly one protocol trait is erased, and every call passes the
conformance dictionary of its type argument (design option C, per-call
dictionaries). The protocol has a `TraitDictionaryContract` with one slot per
requirement; the module that declares a conformance owns its
`TraitDictionary`, holding the size and default initializer of the values and
one adapter per slot that calls the conformance's binding, also the procedures
an intrinsic type's acknowledgement synthesizes. Nothing about the type, its
layout or its procedures is known to the provider.

Each provider of the message has one `TraitErasure`: the same
definition-time-checked body, instantiated by the shared engine with the binder
replaced by `TraitErasedType` and a trailing dictionary dummy per erased binder.
`T(0)`, `s + x(i)` and `/` call the dictionary's slots, recursion such as
`self%sum(x(:m))` calls the entry with the same dictionary, and a generic
procedure called from the body is instantiated once with the erased binder
and receives the dictionary as well. A runtime call such as `av%average(xi)`
passes the dictionary of the conformance selected for its binder where the
call is checked: a `TraitDictionaryValue` for a concrete type, or the caller's
dictionary when forwarded. Without a visible conformance the call is rejected,
so the paper program without `use intrinsics` is diagnosed: no conformance
is discovered implicitly.

Erased values are bytes the dictionary describes. Read-only scalar and
assumed-shape dummies, scalar locals and a scalar result are supported;
arrays keep their bounds, strides (in bytes), sections, reversed strides and
empty extents, and a result is written to storage the caller provides. Values
are copied bitwise, so only plain numeric, logical and derived types of such
components (without allocatable, pointer or finalized parts) have dictionaries.
A dictionary slot of a message with a receiver takes the erased receiver by
address, with `intent(inout)` when the message's receiver is `intent(inout)` or
`intent(out)` and with `intent(in)` otherwise. Only the implementation's passed
object has the receiver's exact INTENT, so the implementation alone resets an
`intent(out)` receiver, once, and a message can modify erased storage of the
body in place. A conformance without a dictionary, for example of a type
with an allocatable component or declared outside a
module, keeps its static uses; its runtime use is diagnosed with the reason.

The body of a runtime generic message may only:

- designate erased values: whole variables, elements with scalar subscripts
  and sections with triplets, including reversed and strided ones;
- assign them between such storage;
- inquire the shape of their arrays with `size`, `shape` and `rank`, and the
  bounds of whole arrays with `lbound` and `ubound`;
- pass them to requirements, and to generic procedures and messages whose
  dummies have a type parameter.

Any other use needs a typed copy, which runtime generic messages do not
implement yet: a vector subscript, an intrinsic procedure, input/output, a
dummy of another type such as `class(*)`, an array constructor, an array
computed by a call, an erased array passed to an elemental procedure (such
as `x < x(1)` with an elemental requirement, whatever its result type),
and the bounds of a section. Internal procedures of such a body are not
implemented yet either. Values of other types are unrestricted, so scalar
controls, intrinsics and output work as usual, and a client may pass any
concrete array expression, including one with a vector subscript.

A conformance whose generic procedure is outside this subset, also through
the generic procedures it forwards its binders to, stays valid static code:
static calls, including `object%sum(x)` through its concrete type, work as
before, and its module publishes no runtime witness, entries or adapters
for it, while its dictionaries and its module's other conformances are
unaffected. Forming its runtime view is diagnosed where the view is formed,
with the construct its body cannot erase, both in its own translation unit
and in a separately compiled client, which finds the construct in the
provider's modfile. The module decides once all bodies of its translation
unit exist; a runtime view formed earlier in the same translation unit
creates the witness then, and its bodies are checked again at the end.
Binders constrained by runtime views are still checked where their
provider is defined.
`--verify-all-passes` keeps these rules after every pass: erased values are
never operands of intrinsics or input/output, arrays of them are descriptors
held only by dummies or pointer associations, never constructors, results
or allocated temporaries, and an erased actual meets only an erased dummy.

A protocol whose requirements a dictionary cannot pass has no dictionaries,
but its conformances and generic procedures keep working statically. That
is the case for a generic requirement, a `type(itself)` argument other than a
receiver that is an array or not a required `intent(in)` scalar, and a
`type(itself)` array or allocatable result. A runtime view of a trait whose
message is constrained by such a protocol is diagnosed with the reason. The
dictionary of a binder is the one of the protocol constraining it, so
forwarding the binder of a derived protocol (`IField`, extending `INumeric`) to
a callee that requires a different protocol (`INumeric`) is outside the erased
subset too; the same forwarding is supported statically, where the conformance
provides each protocol's dictionary. A binder constrained by several traits and
a polymorphic actual argument for an erased dummy are not implemented yet
either.

`traits_paper_ocp` runs the paper program, with its approved
`use intrinsics` and its recorded TD-36 receivers, for both choices in normal
and fast modes and rejects it without that `use`; its split native gate freezes
all five library modules before compiling `main` and checks that each algorithm
library has one open entry and `intrinsics` owns the dictionaries `main`
references. `traits_protocol_separate_01` freezes and hides a provider of
`ISum` and `IAverager` before any derived or `real(real32)` conformance exists;
`traits_runtime_numeric_separate_01.py --case protocol` then compiles a late
module adding `Rational` and `real(real32)` with their own dictionaries and a
driver, checks that the provider has one open entry per generic message and the
clients no provider names, entries or bodies, and runs 75 checks over
`integer`, `real(real64)`, `real(real32)` and `Rational` arrays, including
empty arrays, recursive sections, a reversed strided section and forwarded type
parameters.

## Generic derived types

A derived type in a module can declare generic type parameters, each
constrained by universal traits:

```fortran
type, sealed, implements(ISum) :: PairwiseSum{ISum :: U}
   private
   type(U), allocatable :: other
contains
   initial :: init
   procedure, pass :: sum
end type PairwiseSum
```

Inside the module, `type(U)` names the parameter and `type(PairwiseSum{U})`
the type itself. A procedure bound to the type whose declarations use its
parameters, and every initializer, belongs to the type: an initializer
inherits the parameters without declaring them, and a method can add its own
independent parameters, as `function sum{INumeric :: T}(self, x)`. Calls
through a value of a parameter type, such as `self%other%sum(x)`, use the
parameter's constraints, including their generic messages, and are checked
when the module is compiled. A procedure whose declarations, including those
of a BLOCK of its body, use the parameters depends on them. An `implements`
statement for the type repeats its parameter list:
`implements ISum :: Box{ISum :: T}`.

The POINTER attribute of a `type(U)` component or dummy is retained when `U`
is specialized. Type inference does not infer or relax POINTER, TARGET or
INTENT attributes. A pointer associated with a TARGET dummy can remain
associated after return only when the actual argument satisfies the ordinary
Fortran target-lifetime rules. `traits_generic_type_09` and its standard
specialization check pointer association, mutation and reassociation.

A client names an instance with concrete type arguments,
`type(PairwiseSum{SimpleSum})`, or lets a constructor infer them:
`PairwiseSum(SimpleSum())` tries the type's initializers before its structure
constructor and binds each parameter from the actual arguments, nested
constructors first. Explicit arguments, `PairwiseSum{SimpleSum}(...)`, must
agree with those of the actual arguments; a parameter no actual argument
determines is never guessed; a structure constructor converts the values of
components that are not of a parameter type as usual. Every type argument
needs a nominal conformance to each trait of its parameter visible where the
type is used, and the conformance selected there becomes the instance's
evidence: generic methods of the argument are then called through that
conformance, also in separately compiled clients. The instance records its
evidence in its own scope, so selecting it makes no conformance visible to
the rest of the unit, and two procedures that see different conformances of
one type use two different instances. The conformances a unit declares
itself, of its own types or of intrinsic types such as `implements ISum ::
integer`, exist once the unit's conformances are complete: an argument with
none of its parameter's conformances visible yet, of a type the unit declares
or of an intrinsic type, gets them then, in the scope where it is used.

An instance is an ordinary derived type of the module or main program that
creates it, sealed when the generic type is; equal instances of one module or
program are one type. It
owns copies of the type's procedures, specialized for its arguments, and its
own bindings, initializers and conformances. These are private to the unit.
Owning an instance does not grant the unit additional access to private
components, though: a component that the generic definition declares private
stays private to the module that defines the generic type, and to its
descendants, in every instance (TD-37). Outside that module a structure
constructor of an instance cannot give it a value, while the instance's copies
of the definition's own initializers and methods keep that module's access.
An instance is named like its type applied to its arguments,
`averager{simplesum}`, and its copies' names extend that name; LFortran
accepts identifiers that start with an underscore, but no name a source can
spell contains `{`, so no user entity collides with these or names them, and
a constructor call lowers the instance it resolved rather than a name. No
USE imports them, whether it lists, renames or omits the module's symbols;
only a submodule reaches them, through its host. The unit's public procedures
can still pass values of its instances on. The module that defines the generic
type keeps only its definition, so compiling a client never changes that
module's file or object. A program owns the runtime witnesses and generic
entries of its instances too, when the conformance of every type argument is
a module's or, recursively, that of another such instance of the program:

```fortran
class(IAverager), allocatable :: av
av = Averager(drv = PairwiseSum(other = SimpleSum()))
print '(i1)', av%average(xi)
```

dispatches `average` at runtime through the conformance of
`Averager{PairwiseSum{SimpleSum}}` that the program owns, while every call
inside the instance's methods is a static specialization. A conformance that
another module owns, like `SimpleSum`'s, keeps its runtime evidence there; a
client only specializes its generic bodies for static calls. A conformance
the program writes itself stays static only, also as the evidence of an
instance's type argument: the runtime view of such an instance is diagnosed
where it is formed.

The paper's `static.f90` is registered, unchanged except for its recorded
TD-36 receivers, through
`traits_paper_functional.py` for both inputs, and as the native
`test_paper_separate_static_{normal,fast}` CTests through
`traits_paper_separate.py`, which compiles each module separately into frozen,
archived objects with hidden sources and checks which unit owns each
instance, witness and entry. `traits_generic_type_01` covers explicit and
inferred instances, initializers and structure constructors, nesting,
renamed imports, independent method parameters, a CLASS receiver and runtime
averaging over several instances, with a standard-Fortran oracle.
`traits_generic_type_02` covers evidence selected where an instance is used,
conformances a unit declares later and a program's own conformance used
statically; `traits_generic_type_03` user names like those of instances,
also with leading underscores, structure constructor conversions and
parameters used in a BLOCK; `traits_generic_type_04` and the native
`test_generic_type_private_*` CTests a private module that owns instances,
compiled separately, whose instance entities no USE imports by any name;
`traits_generic_type_05` intrinsic type arguments whose conformances the
unit declares; `traits_generic_type_07` private components that the
definition's initializer and method give values with structure constructors
of the type itself, in instances that a separately compiled client owns;
`traits_generic_type_08` a method that constructs another module's type of
the same name, imported under another name, and the constructors of a type
whose only component does not depend on its parameter.
`continue_compilation_traits_04` and `continue_compilation_traits_05` cover
the diagnostics, and `traits_generic_private_component_01` a private
component of a generic type loaded from its module file.

These are boundaries of the current prototype, diagnosed where they apply:
generic types are declared in modules and instantiated in modules, also the
one that defines them, or in main programs; an `implements` statement
repeats the type's parameter list exactly; initializers have no generic
parameters of their own, and a method's parameters do not reuse the type's
parameter names; a procedure that uses the type's parameters is bound to that
type only and is reached only through its bindings and constructors, not by
name; parameters are constrained by universal traits or are trait
parameters; type arguments are concrete or parameters of the innermost
enclosing generic procedure (see "Trait parameters and procedure components
of generic types"), not of a generic type; and a generic type extends only a
generic type, and a type that is not generic extends an instance only in a
module (see "Extending generic types").
A generic type binds only procedures that use its parameters, and has no
FINAL procedures and no GENERIC or DEFERRED bindings. A method calls a
generic method through a parameter only with its own parameters as type
arguments. Instances are not shared between program units yet: equal
instances created by different units are different types, and the
conformances of an instance are visible only in the unit that created it.

An internal procedure of a main program cannot yet use through host
association a variable of the program whose type is, or holds through
components, arrays, pointers or allocatables, an instance that the main
program creates: such a use is diagnosed as not implemented yet, which
rejects the main program as a whole; with `--continue-compilation` the
program units after it are still analyzed. An internal
procedure reaches the program's variables by having them, and the program
types they need, moved into a module, and an instance cannot be moved there
yet without its procedure copies, initializers, conformances and runtime
evidence. Passing the variable as an argument, declaring an instance in the
internal procedure itself, and host association of an instance a module
creates all work. Moving an instance with all of its entities, which makes
it an instance of that module, is planned once the remaining paper examples
are supported. `continue_compilation_traits_06` covers the diagnostic and
`traits_generic_type_06` the uses that work.

### Extending generic types

A generic type extends a generic type by giving it type arguments, as Swift
writes `class PairwiseSum<V: ISum>: SimpleSum<V>` (TD-45):

```fortran
type, implements(ISum) :: SimpleSum{ISum :: U}
    type(U), allocatable :: basic
contains
    initial   :: init
    procedure :: sum
end type SimpleSum

type, extends(SimpleSum{V}) :: PairwiseSum{ISum :: V}
contains
    procedure :: sum
end type PairwiseSum
...
function sum{INumeric :: T}(self, x) result(s)
    class(PairwiseSum{V}), intent(in) :: self
    type(T), intent(in) :: x(:)
    type(T) :: s
    s = self%basic%sum(x)
    ...
```

The arguments are the extending type's own parameters, in any order and
under any names, or concrete types; the extending type may have parameters
that it does not pass on. Each argument must satisfy the constraints of the
parent's parameter: a parameter must be constrained by the same trait or by
one that extends it, and a concrete type must conform. The parent's name
without arguments, `extends(SimpleSum)`, is diagnosed like any other use of a
generic type's name without its type arguments, and so is the type's own name
without arguments in its procedures. The conformance that the parent adopts is
inherited; repeating it, `type, extends(SimpleSum{V}), implements(ISum) ::
PairwiseSum{ISum :: V}`, is accepted, as in Java, although Swift rejects it.

The definition's parent is the parent's definition. Inside the package, an
inherited component, binding dummy argument or binding result of one of the
parent's parameters has the type that the arguments give it, so `self%basic`
has type `V`; along a chain of generic parents the arguments compose. The
instance `PairwiseSum{X}` extends the instance `SimpleSum{X}` of the same
unit, and in general the parent's instance for its arguments with `X`
substituted. The parent's initializers are not inherited. Inherited bindings
can be overridden, also generic ones as described in "Overriding generic
bindings"; a nonsealed generic type's instances have the member slots.

A structure constructor's positional values follow the component order
(F2018 7.5.4.7), the parent's components first: `PairwiseSum(BasicSum())`
gives `basic` the value `BasicSum()` and infers `V` to be `BasicSum`. The
parent component is given by its keyword:
`PairwiseSum(simplesum=SimpleSum(BasicSum()))` also infers `BasicSum`.

A type that is not generic extends an instance, which its concrete type
arguments name, as Swift writes `class PairwiseSum: SimpleSum<BasicSum>`:

```fortran
type, extends(SimpleSum{BasicSum}) :: PairwiseSum
contains
    procedure :: sum
end type PairwiseSum
...
function sum{INumeric :: T}(self, x) result(s)
    class(PairwiseSum), intent(in) :: self
    ...
```

The arguments must satisfy the parent's constraints. `PairwiseSum` is an
ordinary extended type whose parent is the unit's instance
`SimpleSum{BasicSum}`: it inherits the instance's components (`self%basic`
has type `BasicSum`), bindings and conformances, so it implements `ISum` and
can be a type argument for `ISum`, and it overrides the instance's bindings,
also the generic `sum`, which `class(SimpleSum{BasicSum})` objects then
dispatch to. Its structure constructor takes the inherited components first,
`PairwiseSum(BasicSum())`; the instance's initializers are not inherited.
The symbol table visitor completes such an instance when it declares the
extending type, which needs the evidence of its type arguments at that
point; the body visitor instantiates the bodies of its procedure copies.

A type argument that applies a generic type to a parameter
(`extends(SimpleSum{Wrap{V}})`), extending a generic type from a type outside
a module, extending an instance from a type outside a module or with a type
argument declared in the same program unit, and a parent whose parameter's
constraints bind associated types are diagnosed as not implemented.
`traits_generic_type_extends_01` covers renamed parameters, both constructor
forms, overrides through the parent's instance and a runtime view of the
extension; `traits_generic_type_extends_02` a separately compiled parent;
`traits_generic_type_extends_03` reordered and additional parameters,
concrete arguments, a third level and inherited bindings with parameter
types; `traits_generic_type_extends_04` types that are not generic extending
an instance, overriding and inheriting its bindings, dispatched to through
the instance and used as type arguments; `traits_generic_type_extends_05`
the same with a separately compiled parent; `traits_interop_static` and
`traits_interop_concrete` the colleague's corrected `static.f90` variants;
`continue_compilation_traits_03` and `continue_compilation_traits_09` the
diagnostics.

### Trait parameters and procedure components of generic types

A generic derived type can have trait parameters (DI extension E1) and
procedure-pointer components whose interfaces are instances of generic
abstract interfaces over its parameters (E4). The factory types of the DI
container are of this kind:

```fortran
type, sealed, implements(IFactory) :: Factory1{Trait :: T1, U}
    private
    procedure(ctor1{T1,U}), pointer, nopass :: ctor => null()
contains
    procedure :: create => create1
end type Factory1
...
function create1(self, c) result(res)
    type(Factory1{T1,U}), intent(in) :: self
    class(IResolver), intent(in) :: c
    class(*), allocatable :: res
    res = self%ctor(c%resolve{T1}())
end function create1
```

**Trait parameters.** The binder of `{Trait :: T1}` is a `TypeParameter`
with deferred_attr `TraitParameter`, as for a generic procedure: `class(T1)`
in a component, a method or an interface instance is a trait object of the
trait bound to `T1`, and `type(T1)` is an error. The argument of a trait
parameter is a trait, `Factory1{ILogger, Client}`; the instance records it
as a `GenericTypeInstance` argument whose type is the `TraitObjectType` of
the trait's runtime contract and whose declaration is the trait, without
evidence. A type argument for a trait parameter, a trait argument for a type
parameter and a conformance constraint `P :: U` of a generic type (not
implemented yet) are diagnosed. In an instance's method copy, `class(T1)`
is a trait object of the bound trait, so `c%resolve{T1}()` passes that
trait's descriptor through the trait object `c` (E10), and `self%ctor(...)`
calls the component with the substituted interface. A generic type with
trait parameters can implement a trait, here `IFactory`, and its instances
convert to `class(IFactory)` trait objects like those of any generic type:
`box = Factory1{ILogger, Client}(make_client)` followed by
`x = box%create(c)` dispatches to the instance's copy of `create1`.

**Inference through procedure components (E8b).** A structure constructor
binds the type's parameters from the actual arguments given for its
components. A data component of a parameter type binds as before; a
procedure-pointer component whose interface mentions the parameters binds
them from the actual procedure by the rules of E4
(`bind_type_parameters_from_procedure`, exact match): `Factory1(make_client)`
with `make_client(logger)` taking `class(ILogger), intent(in)` and returning
`type(Client)` is `Factory1{ILogger, Client}`. With explicit type arguments
the actual procedure must agree with them. A parameter that no actual
argument determines is "cannot infer generic type parameter 't1' of
'holder'; provide it explicitly", and an actual procedure that does not match
the interface is diagnosed with the difference, as for a dummy procedure. The
accessibility rules of structure constructors are unchanged: `Factory1`'s
`ctor` component is private, so its structure constructor is usable only in
the module that defines it, which instantiates the type there.

**Instances in the defining module.** The module that defines a generic type
can instantiate it, in declarations and in constructor references of its own
procedures. Such an instance is an ordinary instance owned by that module.
Its procedure copies need the bodies of the type's package, so the body
visitor completes a module's instances after visiting its packages. The
module file of a module that owns instances must resolve every trait contract
they name: the instance's type arguments, the default initialization of its
procedure components and the types its procedure copies substitute for the
parameters reference the contracts that a derived type argument's components
name, as well as that of a trait argument, through imports of the module
(`import_trait_type`).

**Type arguments that are parameters of a generic procedure.** Inside a
generic procedure, a generic type can be applied to the procedure's
parameters, in a declaration, `type(Holder{T1, U}) :: h`, or by a
constructor reference whose actual arguments are forwarded, as in
`f = Factory1(ctor)` with the dummy `procedure(ctor1{T1,U}) :: ctor`:

```fortran
function make_factory1{Trait :: T1, U}(ctor) result(f)
    procedure(ctor1{T1,U}) :: ctor
    class(IFactory), allocatable :: f
    f = Factory1(ctor)
end function make_factory1
```

The type then denotes a *symbolic instance*, `factory1{t1,u}`, a `Struct` in
the scope of the generic (its `Template`) with `GenericTypeInstance`
metadata whose arguments are the generic's binders: it has the definition's
components with the binders substituted, but no bindings, conformances or
procedure copies. The generic's body is checked with it: its components
can be referenced and called, and a value of it converts to a trait object
of a trait its definition implements as a `TraitDeferredPack` whose
constraint is that conformance of the definition. Each specialization of the
generic (`instantiate_trait_signature`) replaces every symbolic instance of
its scope with the instance of the bound type arguments, created in the unit
that instantiates the generic (`bind_symbolic_generic_instances`): its
structure constructors and the types of its values become those of the
instance, and the deferred pack becomes the instance's witness. A
specialization whose arguments are again forwarded binders creates a
symbolic instance in the scope of that generic. A forwarded binder's declared
constraints must imply those of the type's parameter; in declarations,
which precede the generic's constraints, the instance of each
specialization checks the bound type. Calling a binding of a symbolic
instance, `h%run(a)`, is not implemented yet and diagnosed; a type argument
that is a parameter of a generic type, inside its package, stays
unimplemented as before.

`traits_generic_factory_01` is the DI container of the extension without
overloaded generic initializers (E6, E9): `Factory0{U}`, `Factory1{Trait ::
T1, U}` and `Factory2{Trait :: T1, Trait :: T2, U}` with private procedure
components, constructed by the generic helpers `make_factory0/1/2` of their
module with inferred type arguments, stored as `class(IFactory)` trait
objects in a hand-written container whose `resolve{Trait :: P}` resolves
the object graph recursively through `create`. `traits_generic_factory_02`
covers E8b with data and procedure components, explicit and inferred type
arguments in the defining module, in a program and inside generic
procedures, and local declarations of symbolic instances;
`traits_generic_factory_03` the container of `traits_generic_factory_01`
with its modules compiled separately from the program, which instantiates
the generic helpers and factory types from module files;
`traits_generic_factory_04` the type-erasing `Factory` whose generic
initializers box them (see "Generic initializers"), and
`traits_generic_factory_05` its modules compiled separately: a module file
references the conformance by which a forwarded instance of a generic
initializer packs its symbolic instance, the generic specifics of an
imported generic interface such as `~factory`, and the trait contracts of
the component types in an erased generic method through imports;
`continue_compilation_traits_generic_factory` the diagnostics.

## The DI container (Extensions Sect. 4)

The complete dependency injection container of Sect. 4 of the extension
proposal (Traits-for-Fortran `Extensions/traits-di-extension.md`) compiles
and runs as written, and prints the output of its Sect. 4.7:

- `traits_di_container_01`: the container in one file, with Sects. 4.2–4.7
  verbatim; the modules that Sect. 4 does not repeat in full (the
  application's traits and types, and the hash map `FactoryMapMod`) are
  those of the `projected` branch of FortranDIContainer. Counters in
  `PrinterMod` and `WriterMod` and checks after the code of Sect. 4.7 verify
  the object graph.
- `traits_di_container_02`: single logging, `register{ILogger}(SingleLogger)`
  (end of Sect. 4.7), with the `IWriter` registration unused.
- `traits_di_container_03` (expected to fail): the `IWriter` registration
  missing while `ILogger` is registered with `DoubleLogger`; the check of
  `fact` that Sect. 4.5 adds to `resolve` stops with `ERROR STOP No
  registration available for IWriter!`.
- `traits_di_container_04`: the files of FortranDIContainer, verbatim except
  for that correction of `resolve`, compiled separately (the trait modules,
  the other modules and the main program), also with
  `--separate-compilation`.
- `tests/errors/continue_compilation_traits_di_container.f90`: registrations
  rejected at compile time, each with the reason of every specific of
  `register` (Sect. 3.7, rule 3): a type that does not implement the trait
  (`register{ILogger}(Printer)`, Sect. 3.3), a type whose initializer takes
  a configuration value rather than a trait object (Sect. 5, "Dependencies
  must be traits"), and a missing `{P}`, which no argument determines.

The extensions the container uses:

| Construct | Extension |
| --- | --- |
| `resolve{Trait :: P}` of `IResolver` and `Container`, `register0/1/2{Trait :: P, ...}`, `class(P)` | E1, trait parameters |
| `P :: U` of `register0/1/2` | E2, conformance constraints |
| `register{IClient}(Client)`: a type name for the dummy procedure `ctor` | E3, initializers as procedure designators |
| `ctor0{U}`, `ctor1{T1,U}`, `ctor2{T1,T2,U}`; `T1`, `T2` and `U` inferred from `ctor` | E4, generic abstract interfaces |
| `register{ILogger}(DoubleLogger)`: `P` explicit, the rest inferred | E5, partially explicit type arguments |
| `generic :: register => register0, register1, register2` | E6, overloading of generic procedures, with the tie-break above |
| `type_name{P}(qualified=.true.)` | E7, `type_name` |
| `initial :: init0, init1, init2` of `Factory`; `Factory(ctor)` | E8, E9, generic initializers and their overloading |
| `Factory0(ctor)` inferring `Factory0{U}` | E8b, inference through procedure components |
| `c%resolve{T1}()` through `class(IResolver)` | E10, generic messages through trait objects |
| `Factory0{U}`, `Factory1{Trait :: T1, U}`, `Factory2{...}` boxed in `Factory` | Sect. 3.13, type erasure through generic factory types |

Besides, the container uses `initial :: init` initializer bindings
(`Container()`, `Client`, `SingleLogger`, `DoubleLogger`), `implements`,
`sealed`, `abstract interface, extends(ILogger) :: IClient`, and `key :=
...`, LFortran's `:=` declaration with an inferred type.

The main programs of `traits_di_container_01`, `_02` and `_04` end with
`deallocate(cont)`: the end of the program does not finalize its variables,
so the final procedure of `FactoryMap`, which frees the map's entries, runs
only then, and `--detect-leaks` finds no leaks.

## Inheritance and composed constraints

A trait can inherit the requirements of other traits and add its own:

```fortran
abstract interface, extends(IValue) :: ILabeled
    function get_label(self) result(label)
        type(itself), intent(in), pass :: self
        integer :: label
    end function get_label
end interface ILabeled
```

A type implementing `ILabeled` must provide both `get_value` and `get_label`.
It can then satisfy a constraint requiring either `ILabeled` or `IValue`.
Implementing only `IValue` does not satisfy `ILabeled`.

Multiple parents use `extends(A + B)`. A generic parameter can require the
same combination directly, for example `function combine{A + B :: T}(x)`.
An `implements (A + B) :: ConcreteType` block adopts both traits, but does not
implicitly adopt another named child trait. Conformance remains nominal.

Inherited requirements retain their original identities. A diamond through a
shared ancestor does not create duplicate requirements. Identical same-name
signatures declared independently coalesce as a callable requirement while
retaining the obligations of every originating trait.

When a constraint can be satisfied through multiple visible conformance paths,
the canonical implementing procedures and receiver bindings must agree.
Re-exports and an explicit parent conformance agreeing with a child
conformance are not ambiguous; conflicting witnesses are diagnosed rather than
selected by import order. Different-argument-signature inherited overloads
remain a separate implementation stage.

Constrained generic procedures can forward an argument to a helper whose
requirements follow from the caller's declared constraints. For example, an
`ILabeled` argument can be passed to `read_value`, with either
`read_value(object)` or `read_value{T}(object)`. This is checked before concrete
instantiation; a parent-only constraint cannot supply a child requirement.
The shared template instantiator specializes the partially bound helper when
the caller is instantiated.
Forwarding between constrained generics can be mutually recursive: inferred and
explicit type arguments preserve the recursive calls, including after module
serialization.

Exact contract equivalence includes ordinary dummy names, types, kinds, ranks,
array shape categories and extents, character lengths, and procedure/dummy
attributes. In particular, assumed-shape (`a(:)`) and assumed-size (`a(*)`)
requirements cannot coalesce even though both have unknown extents. Result
variable spelling is irrelevant. Concrete implementation dummies can have
different names: the existing positional adapters preserve the trait's public
argument names.

Module trait signatures are checked again after postponed specification
expressions have been resolved. Component-based bounds must agree before ASR
leaves semantics; this diagnostic does not depend on compiler assertions.

## Finite type sets

A named trait can instead enumerate intrinsic types, of any of the categories
`integer`, `real`, `complex`, `logical` and `character`, with their kinds:

```fortran
use iso_fortran_env, only: real64

abstract interface :: INumeric
    integer | real(real64)
end interface INumeric
```

Membership is exact: this set admits `integer(4)` and `real(8)` with the normal
default kinds, not `integer(8)`, `real(4)`, or `complex(8)`. A singleton such as
`abstract interface :: IInteger; integer; end interface` has the same semantics.
Repeated equivalent members are coalesced. Membership supplies implicit
conformance; no `implements` declaration is required or allowed. Derived types
cannot be members yet.

The compiler checks one generic body against **every** declared member, even
when the function is never instantiated:

```fortran
function numeric_sum{INumeric :: T}(x) result(s)
    type(T), intent(in) :: x(:)
    type(T) :: s
    integer :: i
    s = T(0)
    do i = 1, size(x)
        s = s + x(i)
    end do
end function

function numeric_average{INumeric :: T}(x) result(a)
    type(T), intent(in) :: x(:)
    type(T) :: a
    a = numeric_sum(x) / T(size(x))
end function
```

Scalar `+`, `-`, `*`, `/`, comparisons, the binary logical operators `.and.`,
`.or.`, `.eqv.` and `.neqv.`, and the concatenation `//` use the ordinary
intrinsic operator rules for each member. The operands must currently have the
same type parameter. An operation is available only if every member provides
it as an intrinsic operation of standard Fortran, so arithmetic needs numeric
members, ordered comparisons integer, real or character members, the logical
operators logical members and `//` character members. Adding `complex(8)` to
the set makes ordered comparisons invalid, including in unused generic
definitions. Standard Fortran compares logical values with `.eqv.` and
`.neqv.`, not with `==` and `/=`, so logical members have no `==` even though
LFortran accepts it for ordinary logical operands. Integer division stays
integer division. An operation's result must be the type parameter for every
member, or one common type: comparisons give default logical, and `//` on the
one member `character(len=2)` gives `character(len=4)`, while concatenating
members of different lengths, whose result types differ, is not implemented
yet. Whole-array or mixed-binder generic arithmetic and unary generic
operators such as `-x` and `.not. x` are separate stages; scalar array
elements are supported. A scalar value of a type parameter whose members are
all logical is a valid condition of an `IF` statement or construct and of
`DO WHILE`.

`T(expr)` checks the actual intrinsic `int`, `real`, `cmplx` or `logical`
conversion with the target's explicit kind. It does not convert through
default real first. A logical source is not a valid numeric initializer, and
only a logical source converts to a logical member; character members have no
conversion. Conversion currently accepts one scalar source; unsupported
conversion kinds are diagnosed as not implemented. `size` uses its
element-type-independent array inquiry rules. Other intrinsic calls on
type-set parameters are explicitly diagnosed as not implemented, rather than
bypassing definition-time checking.

Both `numeric_sum(values)` and `numeric_sum{real(real64)}(values)` work for
real64 arrays. A type parameter appearing only in the result requires an
explicit type argument; the assignment target does not infer it. Inferred and
explicit `{T}` forwarding preserve the same canonical trait, including a
helper defined later in the module, renamed imports, and separate compilation.
Forwarding between distinct finite traits is not yet implemented, even if
their member lists happen to be equal.
Specializing these generics in specification expressions is not yet supported;
ordinary executable calls complete their signatures and proofs before any
specialized body is copied.

Type-set traits are constraints, not runtime `class(...)` objects, concrete
`type(...)` union variables, or traits that derived types can manually adopt.
Type-set inheritance/composition and composition with nominal constraints
remain separate stages.

The complete executable examples and concrete GFortran counterparts are
`integration_tests/traits_numeric_01.f90` through `traits_numeric_05.f90` and
`traits_numeric_01_oracle.f90` / `traits_numeric_02_oracle.f90`.

### Logical and character members

```fortran
abstract interface :: IFlag
    logical | logical(1)
end interface IFlag

abstract interface :: ICode
    character(len=3) | character(len=5)
end interface ICode
```

A generic over `IFlag` can combine its values with the logical operators, test
them in conditions and convert a logical value with `T(.true.)`; a generic
over `integer | logical` only stores, assigns and passes its values, since the
two categories share no operator. A character member's constant length is
part of the member, as it is part of a character type argument (TD-21 of the
[decisions record](traits-decisions.md)): `character(len=3)` and
`character(len=5)` are two members with their own specializations, and a
`character(len=4)` value belongs to neither. A member written `character`
without a length is `character(len=1)`, as in a declaration. Each
constant-length member has its own closed runtime slots (see Closed numeric
runtime generic methods). `traits_type_sets_01` and
`traits_type_sets_02` cover logical and character members, and
`traits_type_sets_03` reads such sets and their generics from a separately
compiled module.

A member of assumed length, `character(*)`, `character(len=*)` or
`character*(*)`, is the length wildcard: the one member of its kind that
admits character values of every constant length (TD-34). Each length is still
its own type argument with its own specialization (TD-21), so a generic over
`character(*)` called with `character(len=3)` and `character(len=7)` arrays is
specialized twice. The prototype keeps to lengths known at compile time for
now, by the maintainer's choice (TD-34), so an argument whose length is not a
constant, such as an assumed-length dummy, is diagnosed: a character generic
type argument requires a constant length. The wildcard absorbs the members of
its kind and a constant length, so `character(len=3) | character(*)` is
`character(*)`. A generic over it is checked once, against the wildcard: its
operations are those of every length, the comparisons, while `//`, whose
result length depends on its operands, is not implemented for it. A runtime
view of a message over such a set is diagnosed as not implemented too, since
the current closed slots enumerate members, while members of constant length
dispatch at run time. Both runtime-length cases are temporary limits, not
language rules. Members of deferred (`character(len=:)`) or nonconstant length
remain diagnosed as not implemented. `traits_type_sets_04` covers named and
inline sets with the length and kind wildcards, specializations of several
lengths, inferred, explicit and forwarded type arguments and static dispatch,
read from a separately compiled module.

### Kind wildcards

A member written with a kind wildcard, `integer(*)`, `real(kind=*)`,
`complex(*)`, `logical(*)` or `character(kind=*)`, is the union of that type
with every kind that this implementation supports: the kinds of
`ISO_FORTRAN_ENV`'s `INTEGER_KINDS` (1, 2, 4, 8), `REAL_KINDS` (4, 8, 16),
`LOGICAL_KINDS` (1, 2, 4, 8) and `CHARACTER_KINDS` (1), and the real kinds
that have a complex type (4, 8). The proposal's

```fortran
abstract interface :: INumeric
    integer(*) | real(*) | complex(*)
end interface INumeric
```

therefore has nine members. Semantics expands the wildcards, so the trait
records only concrete members: in source order, each wildcard in increasing
kind order, without the members that an earlier one already contributed.
Modfiles, proofs, specializations and closed runtime slots are those of the
equivalent explicit union, and the set admits exactly the operations of all
its members: `x < y` is invalid for it because complex members are not
ordered. `ASRUtils::supported_kinds` is the one list of these kinds, which
declarations also check. `real(10)`, the `C_LONG_DOUBLE` kind, is accepted in
declarations for C interoperability but is not one of `REAL_KINDS`, so
`real(*)` does not include it; it can still be written as an explicit member.
In a character member, a first positional `*` is the length (`character(*)`
is `character(len=*)`, the length wildcard), and `character(kind=*)`, or a
second positional `*`, is the kind wildcard, with the member's length: 1
without one, as in `character(kind=*)`, or any length in
`character(len=*, kind=*)`. Otherwise the type parameters follow the rules of
a declaration, so `character(kind=*, kind=4)`, `character(len=3, *)` and
`character(3, *, 4)` are invalid. Declarations also accept character kind 4
(`selected_char_kind('ISO_10646')`), which is not one of `CHARACTER_KINDS`:
the relational operators give wrong results for its values, so
`character(kind=*)` does not include it, and it can still be written as an
explicit member. `traits_kind_sets_01` calls every
member statically and through closed runtime slots of separately compiled
modules, except `real(16)`, which `traits_kind_sets_02` calls: CI does not run
it with LLVM 7 and 8, which miscompile `real(16)` operations.
`traits_type_sets_01` calls every member of `logical(*)`.

These members are an implementation choice for the open question of what a
wildcard denotes (TD-17 of the [decisions record](traits-decisions.md)), not
an approved rule. They
are this processor's `INTEGER_KINDS`, `REAL_KINDS` and `LOGICAL_KINDS`, the
same on every target, and the complex kinds that LFortran implements: it has
no `complex(16)`, so `complex(*)` lacks the complex type of `real(16)` that the
proposal's "all complex types admitted by the language" would include.

### The intrinsic module `generics`

The proposal's predefined constraints come from an intrinsic module:

```fortran
module user_code
   use, intrinsic :: generics, only: INumeric
   abstract interface :: ISum
      function sum{INumeric :: T}(self, x) result(s)
         type(itself), intent(in), pass :: self
         type(T), intent(in) :: x(:)
         type(T)             :: s
      end function sum
   end interface ISum
end module user_code
```

The runtime builds and installs it like the other intrinsic modules, from
`src/runtime/pure/lfortran_intrinsic_generics.f90`. It exports one trait,
`INumeric`, the closed type set `integer(*) | real(*) | complex(*)`, not the
operation trait of the same name of the OCP example. Every client names this
one declaration, so generics constrained by it, under any local name and in
separately compiled modules, forward to each other. The empty trait
`AnyType` is not in the module: it is predefined and always available, without
a USE, like an intrinsic type name (see "Unconstrained parameters and
`AnyType`"). The module's name and
its contents, `INumeric` only, are a candidate catalog for the open question
of the predefined traits (TD-18), not approved language; only the lookup
below is standard Fortran.

A USE accesses it by the ordinary rules for intrinsic modules (F2018 14.2.2):
with the `INTRINSIC` module nature always, even when the program has a
`generics.mod` on the module search path; with `NON_INTRINSIC` never, so that
USE needs a module of the program; and without a module nature only when no
module of the program named `generics` is accessible, that is defined earlier
in the same source or found as a modfile, a readable, non-empty
`generics.mod` (the empty placeholder that a submodule named `generics`
leaves is no module). A program's own module `generics` therefore keeps
working and is never shadowed, but one scoping unit cannot access both it and
the intrinsic module. A module that uses the intrinsic module
records it under its runtime name, `lfortran_intrinsic_generics`, as its
dependency, so a client of its modfile loads the same module from the runtime
without any provider of the program, and every use of it names one module and
one `INumeric`. A USE never takes another module for the intrinsic one: a
module of the program named `lfortran_intrinsic_generics`, usable by that
name, is reported where a USE would access the intrinsic module instead of
standing in for it, and an installation without the runtime module reports the
intrinsic module `generics` as not found. A modfile dependency, however, is
resolved by name, like that of any module, because modfiles do not record
module natures: when a translation unit defines a module named
`lfortran_intrinsic_generics` and also uses a separately compiled module that
depends on the intrinsic module, that dependency binds to the program's
module, and only the ASR verification of builds with assertions rejects the
result. Giving a module of the program the runtime module's name is therefore
not supported. `traits_generics_module_01` to `_03` cover separate
compilation, renamed imports, a program's own module `generics` and the USE
without a nature, and `_04` the `real(16)` member through the same modules
(not run with LLVM 7 and 8 either);
`continue_compilation_traits_kind_sets_internal_name` covers a module of the
program with the runtime module's name.

### Inline finite constraints

A generic can declare a finite constraint directly, using the same exact
membership, all-member body checking, conversions, and specialization rules:

```fortran
function mean{integer | real(real64) :: T}(x) result(r)
    type(T), intent(in) :: x(:)
    type(T) :: r
    integer :: i
    r = T(0)
    do i = 1, size(x)
        r = r + x(i)
    end do
    r = r / T(size(x))
end function
```

Singletons such as `{integer :: T}` and `{real(kind=8) :: T}` are also
supported. For backward compatibility, a **bare** intrinsic-looking name,
such as `integer` or `real`, denotes a visible named trait when there is one;
otherwise it denotes the intrinsic singleton. Ordinary variables with those
names do not shadow the intrinsic constraint. An explicit kind (`integer(4)`)
or a union (`integer | real(8)`) unambiguously specifies intrinsic members,
even when a same-named trait is visible. Fortran keywords are not reserved.
A binder without a constraint, `{T}`, is unconstrained (`{AnyType :: T}`).

Each inline constraint belongs to one binder of one generic definition.
Repeated explicit and inferred calls, self-recursion, imports, renaming, and
re-exports retain that identity, including when a public generic is exported
from a private-by-default module. Equal member lists in different definitions
are not interned together. Forwarding between distinct finite constraints,
including identical inline lists, remains unsupported; use the same named
finite trait for cooperating generics.

See `traits_numeric_06.f90` for means and self-recursion,
`traits_numeric_09.f90` for singleton/shadowing controls, and
`traits_numeric_10.f90` and its modules for separate compilation.

## Associated types and receiver effects

A trait can declare an associated type, a placeholder that each implementation
infers from the bindings of the messages that use it (paper sections
`sect:tats` and `sect:associated_types_usage`):

```fortran
abstract interface :: IAppendable
    type :: Element
    subroutine append(self, item)
        type(itself), intent(inout), pass :: self
        type(Element), intent(in) :: item
    end subroutine append
end interface IAppendable
```

`type :: Element` declares a type parameter of the trait's scope. A conformance
binds it to the type of the corresponding dummy argument or result of its
binding, at its first use, and every other use must agree: `Vector{U}` binds
`Element` to `U`, so each instance binds it to its own type argument, and a
binding of `integer` and another of `real` for the same associated type is
diagnosed. A character binding needs a constant length. An associated type that
no message uses cannot be inferred and is diagnosed. A trait with associated
types is a generic constraint only (paper `sect:restrictions`): it has no
runtime contract, and `class(IAppendable)` is diagnosed. Such a trait can constrain
a generic procedure or derived type. Each constrained binder gets fresh dependent
type parameters, shared by all its messages. Specialization infers these from
the selected conformance; forwarding preserves the caller's associated types.
Different binders can implement the same trait with different associated types.
For example, a generic body can pass `subject%observer()` to
`subject%registerObserver(...)` without naming their shared associated type.
Extending a trait with associated types, generic messages with an associated-type
dummy argument, and constraints using generic messages returning associated types
are not implemented yet.
A generic message may have a result of an associated type, which each binding
must give the implementation's one type, such as `real(8)` or
`character(len=5)`: a binding that returns a type parameter of its own generic
procedure, another type at each call, is diagnosed, since an associated type is
one type for each implementation. A type parameter of a generic type's package,
`U` of `Vector{U}`, is fixed for each instance and binds it as above.

An unconstrained generic type parameter, `Vector{U}` or
`Vector{AnyType :: U}`, admits any type (the empty trait `AnyType`): it has
no constraint and its instances record
no evidence. A character type argument is the complete type, including its
constant length: `Vector("John ")` is `Vector{character(len=5)}`, and
`Vector{character(len=2)}` is another instance.

An instance copies every procedure of its package, whether or not the
program calls it. The copies do not call defined input/output procedures yet
(`ASRUtils::defined_input_output_procedure`), and they transfer a derived type
item by default input/output only for formatted output of a type whose
components can be transferred (`ASRUtils::default_transfer_blocking_component`).
Any other transfer of a derived type item in a copy (output of a type with a
`write(formatted)` procedure or with an allocatable or pointer component,
input, or unformatted output) is therefore diagnosed as not implemented yet
where the instance is created, even when the procedure is never called; the
message tells a needed defined procedure apart from an unavailable default
transfer. A transfer that semantics resolved to the defined procedure of a
concrete type in the package itself is kept. This is a temporary limitation:
whether such a binding should only be rejected when it is used is a separate
design decision, deferred until the remaining paper examples work. Instances
of intrinsic types and of derived types whose components can be transferred
print as usual, and so do types whose defined input/output is for another
transfer (`traits_associated_04`, `traits_associated_05`).

A message's effect on its receiver is the receiver's declared INTENT (TD-36,
replacing the earlier PAPER-D07 and TD-10 rules, under which a mutating
binding served direct concrete calls only). `append` above declares an
`intent(inout)` receiver, and its bindings take their passed objects with
`intent(inout)`. Every call checks its receiver under the ordinary Fortran
rules, whatever path dispatches it: a direct call, a generic call through a
constrained type parameter, or a call through a runtime view, an owner, a
pointer, a projection or an association. The object passed as an
`intent(inout)` or `intent(out)` receiver must be definable, so an `intent(in)`
dummy, view or owner, a part of one, a named constant, and an associate or
SELECT TYPE name whose selector is not a definable variable, such as an
expression or a parenthesized variable, are diagnosed; an `intent(in)` pointer
dummy protects only its association, so its target can be the receiver.
Pointer and allocatable receivers are diagnosed, as for any passed-object dummy
(C760). The verifier checks that each binding's passed-object INTENT is its
message's receiver INTENT, and that each runtime slot and adapter passes the
receiver as its origins require.

The paper's `vector.f90` (`traits_paper_vector`, its oracle and the
`test_paper_functional_{normal,fast}` and `test_paper_separate_vector_{normal,fast}`
CTests), whose `append` message declares its `intent(inout)` receiver
(TD-36), needs Fortran 2003 reallocation on assignment for
`elements = [elements, item]`, which LFortran's default mode leaves to
`--realloc-lhs-arrays`. `traits_associated_01` checks associated types and
unconstrained storage, `traits_associated_02` mutating appends through
variables, an `intent(inout)` dummy and a nested instance, `traits_associated_03`
direct mutation through a universal trait next to its read-only views and
generic calls, and `continue_compilation_traits_associated` the diagnostics.
`traits_associated_08` checks associated-type constraints, independent binders,
generic derived-type method calls and generic-procedure forwarding.
The `traits_receiver_intent` tests (see "Receivers") call mutating messages
through views and constrained type parameters.

## Current boundaries

The static implementation covers module-scoped trait declarations, inheritance
and composition, ordinary function/subroutine signatures, explicit scalar
receivers with `intent(in)`, `intent(inout)`, `intent(out)` or no INTENT,
declared associated types, named `pass`, and `nopass`.
Traits are enabled by default and produce a portability warning. GFortran does
not accept this extension; separate standard-Fortran oracle tests cover the
equivalent concrete computations.

Character- and array-valued trait methods still encounter a separate
aggregate-return lowering limitation in the default compilation pipeline.
The dependent-signature declaration fixtures have ASR reference coverage through
`function_call_in_declaration`, not LLVM integration coverage. A standard-Fortran
oracle checks the concrete computations through the default compilation pipeline.

The broader proposal is not yet implemented. In particular, pointer trait
results, OPTIONAL, VOLATILE, ASYNCHRONOUS and coarray receivers,
`type(itself)` arguments of messages other than their receivers,
associated-type projections in generic code, unrestricted intrinsic
capabilities, generic derived types beyond the boundaries described in their
section, runtime views over operator requirements, runtime generic methods
outside the erased subset of open protocols, and unrestricted generic-method
signatures are separate implementation stages. Existing `:=` inferred
assignment is a different extension and is not required to use static traits;
in a generic body it also declares a variable of a type parameter from a value
of that type (`traits_infer_01`). Forwarding that mixes concrete and deferred
type arguments, or crosses nested or shadowed generic-binder scopes, is not
implemented yet.

## Borrowed runtime dispatch

A scalar `class(IValue), intent(in)` dummy borrows an exact nonpolymorphic
concrete actual with visible nominal conformance, or a polymorphic `class(T)`
actual whose declared type conforms (see "Trait objects formed from
polymorphic objects" below):

```fortran
function observe(object) result(value)
    class(IValue), intent(in) :: object
    integer :: value
    value = object%get_value()
end function
```

The same independently compiled `observe` accepts unrelated implementing types.
It requires only the contract module, not implementation modules. The
construction site selects evidence once; forwarding the same view preserves
its payload address, concrete dynamic metadata, and selected witness. Neither
packing nor forwarding allocates, clones, or finalizes the payload.
Scalar components and array elements borrow their original storage just like
whole scalar actuals; this does not introduce array-valued trait views.

Each witness owns its typed adapter procedures in a separate symbol table.
Static-only backends can ignore this runtime evidence without losing existing
static trait lowering; a source-level runtime view still requires a supported
backend.
Fortran inspection preserves experimental trait declarations and implementations.
Executable Fortran output leaves this compile-only metadata as comments and
continues to reject actual runtime views with an explicit backend diagnostic.

Supported methods are functions with scalar integer, real, complex, logical
or constant-length character results, and subroutines. A message that is not
generic may also return an array of these types, allocatable or of explicit
shape (see "Array results" below), and derived-type, polymorphic and
allocatable scalar results, also `class(*), allocatable` ones (see
"Derived-type, polymorphic and allocatable results" below). Arguments are scalar
integer, real, complex, logical, character, or nonpolymorphic derived-type
values, or required, nonallocatable, nonpointer assumed-shape arrays of an
intrinsic numeric or logical type or of character of a constant length. The
arrays of a message that is not generic have any INTENT (see "Array arguments"
below); those of a generic message are read-only, a temporary limit of this
implementation. A message that is not generic may also take such arrays of
explicit shape (see "Explicit-shape array arguments" below).
A non-generic message can also take optional ordinary scalar/array arguments
and allocatable intrinsic arrays (see "Optional and allocatable arguments").
A message that is not generic may also take bare views of runtime traits as
arguments other than its receiver (see "Trait-object arguments" below).
It may also take ordinary scalar `class(DerivedType)` arguments with
`intent(in)` or `intent(inout)`, preserving their dynamic type and ordinary
class calling convention. These arguments must be required, nonallocatable,
nonpointer, and have no VALUE, TARGET, VOLATILE or codimension attributes;
unlimited polymorphism is not included. This supports incremental migration
where a trait message still uses an inheritance-based interface.
`traits_runtime_class_argument_01` checks dispatch and mutation through both
concrete and polymorphic actuals, with a standard inheritance oracle.
A message that is not generic may also take arrays of derived types,
polymorphic or not, of assumed or explicit shape, also allocatable ones, and
allocatable scalar `class(DerivedType)` and runtime trait views, such as an
`intent(out)` factory argument, with any INTENT. They keep the ordinary
calling convention: arrays pass their descriptors and allocatable scalars
their owners by reference. A reported module declared
`class(AbsType), intent(inout) :: arr(:)` in one trait and
`class(ITrait1), allocatable, intent(out) :: obj` in another;
`traits_runtime_derived_array_01` dispatches both through runtime views, also
with the `--fast` pass that promotes allocatable arrays, which keeps an actual
associated with an allocatable dummy of a trait call allocatable.
Array descriptors pass by reference, so strided, reversed and empty sections
reach the implementation without a copy. Normal argument
intents, kinds, keyword names, and the ordinary Fortran calling convention
apply. BIND(C) contracts
or implementations remain available statically but do not provide runtime
dispatch in this slice. A message called through a view receives the view's
payload as its receiver: an `intent(in)` view calls messages whose receivers
are `intent(in)` or have no INTENT, and an `intent(inout)` view also those
whose receivers are `intent(inout)` or `intent(out)` (see "Receivers"). A slot
passes the payload's address; only the provider's implementation resets an
`intent(out)` receiver, and the adapters that fill the slot never repeat it.
Named non-first PASS and NOPASS are supported. NOPASS still dynamically
selects the implementation from the witness.
Dynamic calls obey the contract's PURE attribute: a PURE consumer cannot call
an impure message, and each binding must preserve required PURE and ELEMENTAL
attributes. A binding may be PURE even when its contract does not require it.

Character arguments use the ordinary data-pointer and trailing hidden-length
calling convention. The shared `string_length_arguments` pass lowers trait
declarations, normalized slots, witness adapters, and generic entries together.
A constant-length character result is the last argument that
`subroutine_from_function` makes of it, in the slots, adapters and entries
alike, while trait declarations keep their results.
Erased operation wrappers forward the hidden lengths as part of the selected
calling convention; impure calls in character actuals are evaluated once.
`traits_runtime_character_01` checks these paths across module compilation,
including static and erased generic forwarding and side-effecting substrings.
The verifier compares a binding with its message by their explicit arguments:
all of them before the pass, and all but the hidden lengths after it, which the
pass manager tells it by verifying that pass and every later one with
`ASRVerifyOptions::string_length_arguments` set. A binding of an associated
type bound to a character type has a hidden length that its message lacks, and
a trailing explicit `integer(8), value, intent(in)` dummy is never taken for one
(`traits_associated_06`).

Bare borrowed view dummies require explicit `intent(in)` or `intent(inout)` and
cannot be pointer, allocatable, or VALUE. A scalar view dummy can be OPTIONAL,
as a further report declares `class(ISomeTrait), optional, intent(in) :: obj`,
also in a message that is not generic: the shared optional-argument pass gives
it a presence flag, and an absent actual is an uninitialized local view that
is never accessed. The verifier accepts a local view only when every reference
to it is such an actual argument.
`traits_runtime_optional_view_01` omits, passes and forwards such views,
statically and through a runtime view; an optional trait array dummy is
diagnosed as not implemented (`traits_optional_array_01`). A separate INTENT statement
is equivalent to an inline INTENT attribute; eligibility is checked on the
completed procedure interface. Saved or initialized borrowed view storage is not
supported. A structure constructor or a concrete nonallocatable, nonpointer
function result can be borrowed as an ordinary or generic procedure's
`intent(in)` view actual for the duration of that call; existing result storage
and its lifetime
are unchanged. A named constant, or a component of one, is such a value
rather than storage: it is borrowed as the structure constructor of its value,
derived from the named constant itself (`traits_runtime_borrow_03`). A named
constant is never finalized, so one of a finalizable type, or of a type whose
components have defined assignment, is diagnosed as not implemented rather than
borrowed through a copy. So are an element of a named constant array, or a
component of one, that carries a folded value, which is not derived from the
named constant, and a constant passed as an open generic method's
type-parameter argument. Closed type-set arguments, including literal and named
numeric constants, select member slots and are passed unchanged.
Generic resolution, including `initial` constructors, first
matches specifics exactly, as in ordinary Fortran: a view dummy then accepts
only a view of an equal contract. Only when no specific matches exactly may a
view dummy accept a view whose contract implies its own, or a nonpolymorphic
derived value whose visible implementations provide every required trait,
the same nominal evidence its association then selects. A reference that more
than one specific accepts in that second tier is diagnosed as ambiguous.
Trait arrays other than assumed-shape dummies (see "Trait arrays"),
pointer, trait-object and unlimited polymorphic array method results, derived-type results that are finalized and not allocatable, array
and allocatable results of generic messages and unrestricted generic methods
remain unsupported. A plain nondummy trait local is
invalid, not an implicitly owning box. Concrete SELECT TYPE inspection, described
below, tests concrete identity and real implementation inheritance; a
`CLASS IS (ITrait)` guard queries the conformance of the dynamic type at run
time (see "Conformance queries in SELECT TYPE" below).
Universal traits with supported open scalar or closed type-set generic methods
have runtime contracts; other generic signatures are diagnosed as not
implemented. Type-set traits remain constraint-only.

An `intent(inout)` view dummy designates the payload of its actual, which must
be definable under the ordinary Fortran rules: a concrete variable, a component
or an array element of a definable object, an allocated owner that is not
`intent(in)`, a pointer's target (also through an `intent(in)` pointer dummy,
which protects only the association), another `intent(inout)` view, or the
associate name of a definable selector. A named constant, a structure
constructor, a function result, a parenthesized designator such as `(x)`, and an
`intent(in)` object, view or owner, or a part of one, are diagnosed. The view
borrows the original payload address and selected
witness exactly as an `intent(in)` view does, including when it is weakened to
a parent or a member of a combination: nothing is copied in or out, finalized
or rebound. The view is neither an owner nor a pointer, so assigning,
allocating, deallocating, pointer-associating or nullifying it, and passing it
to an allocatable or defining pointer dummy, are diagnosed; the dynamic type of
the payload and its selected implementations cannot change. The payload is
modified by the view's messages with `intent(inout)` or `intent(out)`
receivers, through concrete SELECT TYPE inspection, whose associate name is
definable for an `intent(inout)` selector, and by forwarding the view to
another `intent(inout)` view or, after inspection, to an ordinary dummy. A
PURE subroutine can have an `intent(inout)` view dummy; a PURE function cannot
(C1592). `intent(out)` and omitted intents of view dummies remain unsupported
implementation limits (TD-35); they are unrelated to the INTENT of a
message's receiver.

The private same-build/target LLVM borrowed representation is a stack descriptor
containing concrete CLASS metadata, the original payload address, a concrete
lifecycle pointer, and independently selected inline method slots. Concrete inheritance and storage are
unchanged. Contract slots are unrelated to concrete TBP table offsets.
Verification checks referenced slot interfaces and witness evidence at each
use, independently of the order of their defining modules and consumers.
Provider-owned tables/adapters are emitted even if the provider never packs a
view. Nominal metadata linkage uses defining scopes, not same-spelled local
type names or structural equality. No cross-version or cross-DSO ABI is promised.

`traits_runtime_01`, `traits_runtime_03`, `traits_runtime_scalar_01`, and
`traits_runtime_borrow_01` and `traits_runtime_borrow_02` exercise execution,
PASS/NOPASS, ordinary scalar
arguments, identity, and borrowing lifetime. `traits_runtime_borrow_04` checks
`intent(inout)` views of each kind of definable actual at their original
addresses with exact FINAL counts, against the standard CLASS counterpart
`traits_runtime_borrow_04_oracle`; `_05` checks their forwarding, projections,
definable associations, named non-first PASS, NOPASS, keywords, procedure
dummies and pointers, generic resolution and PURE subroutines; the
contract-only consumer of `traits_runtime_inspection_separate_01` modifies
pointer targets and owners through an `intent(inout)` combination view; and
`continue_compilation_traits_inout` checks the diagnostics. `traits_runtime_separate_01.py`
compiles the contract-only consumer before both providers in fresh processes,
checks unresolved ASR and indirect LLVM calls, and links/runs with an unchanged
provider archive. It is registered in CTest in normal and fast configurations.

### Trait-object arguments

A message may take a view of a runtime trait as an argument that is not its
receiver, such as the estimates that `ICoeffs` updates:

```fortran
abstract interface :: ICoeffs
    subroutine update(self, estimates)
        type(itself), pass, intent(inout) :: self
        class(IEstimates), intent(inout) :: estimates
    end subroutine update
end interface

type :: MyType
    class(ICoeffs), allocatable :: coeffs
    class(IEstimates), allocatable :: estimates
end type MyType
...
call self%coeffs%update(self%estimates)
```

Such an argument is a bare view dummy of the message, with the rules of the
bare view dummies of ordinary procedures above: an explicit `intent(in)` or
`intent(inout)`, required, without VALUE, and here also without TARGET or
VOLATILE. The `update` slot of `class(ICoeffs)` takes the `IEstimates` view
after its receiver, and every call of `update`, dynamically through a view,
owner or pointer, statically on a concrete receiver, or in generic code,
associates the actual as an ordinary call associates a bare view dummy: an
owner such as the allocatable component `self%estimates`, a pointer's target
or a concrete variable is borrowed with its selected witness, a value only by
an `intent(in)` argument, a view of a child trait is projected and a view is
forwarded, in explicit `TraitBorrow`, `TraitPack` and `TraitProject` nodes.
Nothing is copied, finalized, allocated or reassociated. The slot passes the
view by reference and the witness adapter passes it on unchanged, so the
implementation sees the original payload address, dynamic type and selected
implementations. The argument's INTENT is independent of the receiver's
(TD-36): a message with a read-only receiver can modify an `intent(inout)` view
argument, whose actual must be definable as in any call, and a read-only
argument also accepts a value. An implementation declares the argument with
exactly the message's contract and INTENT. The argument's trait needs a runtime
contract where the message is declared, so a message of a trait that takes a
view of that same trait is diagnosed as not implemented, as are allocatable or
pointer view arguments, TARGET or VOLATILE ones, and view arguments of generic
messages. An open generic message whose binder such a trait constrains erases
the binder to its view as for any other trait, and the operation wrappers
forward the views.

An ordinary procedure's view dummy is associated the same way, whether it is
called directly or through a type-bound subroutine or function: a trait owner
is borrowed, a concrete variable packed and a view forwarded. The reported
`res = obj%my_method(tobj)`, a type-bound function taking a `class(ITrait)`
owner and returning a `class(IResultTrait), allocatable` object, is run by
`traits_runtime_binding_function_01`, also with a concrete actual, a
forwarded view and an integer result.

`traits_runtime_view_argument_01` runs the reported `MyType`, whose private
`coefficients` binding borrows the allocated `estimates` component for
`update`, and borrows concrete variables, array elements, owners, pointer
targets (also through `intent(in)` pointers), forwarded views and projected
child-trait owners at their original addresses with their own implementations:
by position and keyword, with named non-first PASS and NOPASS, with read-only
receivers and arguments, statically, and without finalization.
`traits_runtime_view_argument_01_oracle` checks the same calls with standard
CLASS; LFortran rejects its `intent(in)` pointer forwarding (#14252), so it is
registered for GFortran only. `traits_runtime_view_argument_02` forwards view
arguments through a static generic procedure and through the operation
wrappers of an erased generic message. `traits_runtime_view_argument_separate_01`
compiles the argument's trait, the message's trait, a contract-only consumer
and two providers of same-named types separately. The diagnostics are checked
by `continue_compilation_traits_view_argument`, and the reference test
`traits_view_argument_mytype.F90` compiles the reported module, unchanged,
with `-c`.

### Array arguments

An assumed-shape array argument of a message that is not generic keeps its
ordinary INTENT, as the scalar arguments do. A later report extends `ICoeffs`
with an array that `update` modifies, next to a view of `IEstimates`, which is
now a trait without messages:

```fortran
abstract interface  :: IEstimates
end interface

abstract interface :: ICoeffs
   subroutine update(self,estimates,beta)
      type(itself), pass, intent(inout) :: self
      class(IEstimates),  intent(inout) :: estimates
      real(8),            intent(inout) :: beta(:)
   end subroutine update
end interface

real(8) :: beta(12)
...
call self%coeffs%update(self%estimates,beta)
```

The call passes the module array `beta` through an explicit
`ArrayPhysicalCast` to a descriptor, as an ordinary call does, and the slot and
the witness adapter pass that descriptor on by reference: the implementation
defines the elements of the caller's own array, also of a strided or reversed
section, without a copy in or out, and an `intent(out)` array keeps a declared
lower bound such as `x(0:)`. The actual of an `intent(inout)` or `intent(out)`
array must be definable, as in any call with a nonpointer, nonallocatable
array dummy of that INTENT, which shares the check of the bare view dummies:
a named constant, an `intent(in)` array, or a section of either, a
parenthesized variable, an expression, the associate name of an expression or
a part of one, and a section with a vector subscript are diagnosed, while a
section of a pointer's target, also of an `intent(in)` pointer, and a pointer
component of an `intent(in)` object are definable. As in an ordinary call,
the associate name of an `intent(in)` array or of a section with a vector
subscript is not diagnosed yet. An implementation declares the array with
exactly the message's INTENT. The array arguments of a generic message keep
their read-only limit for now, in closed member slots and erased generic slots
alike: a trait whose generic message takes an array with another INTENT has no
runtime contract, and using it as a view is diagnosed as not implemented.

`traits_runtime_array_inout_01` compiles the reported module unchanged and
calls its `coefficients` binding through a `MyType` variable and a
`class(MyType)` owner with two implementations of each trait: every call
updates all twelve elements of the module's `beta` in place, the selected
receiver and the borrowed estimates, inspected with SELECT TYPE because
`IEstimates` has no messages. It is registered for normal and separate
compilation. `traits_runtime_array_inout_02` passes whole arrays and strided,
reversed, row and pointer sections, allocatable arrays, forwarded
assumed-shape dummies and pointer targets to `intent(inout)`, `intent(out)`
and omitted-intent real, integer, character and logical arrays through
owners, pointers and views, with read-only and `intent(inout)` receivers and
in a function message, and checks contiguity, every defined element and the
elements outside each section. `continue_compilation_traits_array_inout`
checks the diagnostics, also of associate names, through views, and for
comparison through ordinary calls and static bindings.

An array argument of a message that is not generic may also have the TARGET
attribute, as a reported module whose `MyType` holds a
`class(ITargetTrait), allocatable :: obj` component declares it:

```fortran
abstract interface :: ITargetTrait
   subroutine method(self,a)
      type(itself), pass,   intent(inout) :: self
      real(8),      target, intent(in)    :: a(:)
   end subroutine method
end interface
```

The slot and the witness adapter pass the caller's descriptor on by
reference, so a pointer that the implementation associates with the dummy
stays associated with an actual that has the TARGET attribute after the call,
as in an ordinary call. An implementation declares each argument with
exactly the TARGET, CONTIGUOUS and VOLATILE attributes of the message, as it
does its INTENT, OPTIONAL and VALUE attributes. `traits_runtime_target_argument_01`
keeps pointers to a `real(8)` and a derived-type array through an allocatable
component view, and `traits_target_mismatch_01` checks the diagnostics of an
implementation whose attributes differ.

### Trait arrays

An assumed-shape dummy `class(ITrait) :: arr(:)` is a runtime trait array: a
borrowed view of an array whose elements share one dynamic type, as the
elements of a Fortran `class(T)` array do (TD-46). The reported module takes
one as a message argument:

```fortran
abstract interface :: IClient
   subroutine user(self, arr)
      type(itself), pass,   intent(inout) :: self
      class(ISomeTrait),    intent(inout) :: arr(:)
   end subroutine user
end interface
```

A nonpolymorphic derived-type array of the same rank is borrowed in place
with the witness of its element type: a whole array of any layout, a
component, or a section without a vector subscript, also strided or
reversed, in an explicit `TraitPack` whose payload is the array and whose
type is the array of views. A trait array is forwarded unchanged. An element
`arr(i)` is a view of that element, whose messages dispatch, also through a
defining receiver, and which can be passed to a scalar view dummy; `size`,
`lbound`, `ubound` and `shape` inquire the array. Nothing is copied, so a
defining callee updates the actual's own elements. A message that is not
generic may take a trait array of INTENT(IN) or INTENT(INOUT), which its slot
and witness adapter pass on unchanged. The array is a byte descriptor of the
borrowed elements, as an erased array is, followed by the view of their
dynamic type without a payload; an element's view takes that view and the
element's address.

A deferred-shape allocatable trait array, a dummy or a local variable, owns
its elements, which also share one dynamic type. A later report returns one
from a message:

```fortran
abstract interface :: ITraitTwo
   subroutine method(self, arr)
      type(itself),     pass,        intent(in)  :: self
      class(ITraitOne), allocatable, intent(out) :: arr(:)
   end subroutine method
end interface
```

An implementation allocates the elements with a type specification or a
concrete scalar SOURCE and the bounds of each dimension, as
`allocate(Cell :: arr(0:n - 1))`, in a `TraitArrayAllocate` that selects the
witness of their type. A SOURCE that is a scalar trait object, an owner, a
view or an element of a trait array, as `allocate(arr(n), source=x(1))`,
gives the elements its dynamic type and witness instead: the
`TraitArrayAllocate` has no witness, the header of the elements is the
source's view, projected to the owner's contract, without its payload, and
the size of an element is read from the type information of the source's
dynamic type. The storage is contiguous and described in bytes, as a
borrowed trait array's is, with the view of the elements' type after the
dimensions; each element is default-initialized or initialize-copied through
the witness's lifecycle. DEALLOCATE, the entry to an `intent(out)` dummy and
the end of the owner's scope destroy each element through the same lifecycle,
finalizing its components, before freeing the storage. `allocated`, `size`,
`lbound` and `ubound` inquire an owner, its elements are views as above, and
it is passed to a borrowed trait array dummy, or to an allocatable trait array
dummy of the same contract and rank, also through a slot of a message that is
not generic.

A deferred-shape allocatable trait array can also be a component, as a
third report declares:

```fortran
type :: MyType
   class(ITrait), allocatable :: arr(:)
end type MyType
```

It is allocated, inquired, indexed and passed as an owner variable is, through
any definable designator: of a scalar, an array element, a nested or extended
structure, an allocatable structure or a module variable. Its descriptor is
created on its first allocation, as other allocatable array components'
descriptors are. Intrinsic assignment of the containing structure gives the
component the bounds, dynamic type and witness of the source's and an
independent initialize-copy of each element, made before the elements it held
are destroyed, so a structure can be assigned to itself; an unallocated source
deallocates it. Finalizing the structure destroys its elements and frees the
descriptor.

A section of a trait array, an owner, a component or a borrowed dummy, is
passed to a trait array dummy of the same contract, as a fourth report does:

```fortran
class(ITrait), allocatable :: objs(:)
allocate(MyType :: objs(2))
call process(objs(1:1))   ! subroutine process(obj); class(ITrait), intent(in) :: obj(:)
```

The section is a descriptor of the selected elements in place, never a copy:
the array's data address, offset and strides are in bytes, so the section's
first element and strides are computed in bytes, and it keeps the element
length and the view of the elements' dynamic type. Strided, reversed, empty
and rank-reducing sections are passed, also through a slot of a message, and
a defining callee updates the caller's own elements. The section's view
references the contract in the caller's scope, also for a section of a
component of a type of another scope. A section with a vector subscript is
diagnosed as not implemented; one that is the actual of an `intent(inout)`
dummy is not definable, as in any call.

A scalar runtime trait object, concrete value or view can be assigned to an
allocated owner whose elements have its dynamic type, as a further report does
with `arr = MyType()` after `allocate(MyType :: arr(1))` (F2018 10.2.1.3): the
array keeps its bounds and each element is assigned an independent copy of the
value, made once before the elements are assigned, so an element of the array
itself can be the value. A value of another dynamic type, or an unallocated
array, would require the array to be allocated with the shape of the scalar,
which has none, and stops the program with an error.
`traits_runtime_array_assign_01` assigns to local, component and rank-two
owners, also with `--detect-leaks`.

An element `arr(i)` of a definable trait array, an owner or a borrowed dummy
that is not `intent(in)`, is assigned a concrete value or a trait object of
the dynamic type that the elements share, as `arr(i) = old(i)`: a
`TraitAssignment` whose target is the element's view. The value is
snapshotted first, so it may be an element of the same array, and then
assigned to the element in place through the witness's lifecycle; a value
of another dynamic type stops the program with an error that names the
assignment's location and both dynamic types, "cannot assign a value of
dynamic type 'circle' to an element of an array of dynamic type 'square'",
since the element cannot change the type of the whole array. Fortran forbids
intrinsic assignment to a polymorphic variable that is not allocatable, so
this is an LFortran extension, and each such assignment gets a located
"LFortran extension" warning; the runtime check gives it the meaning it has
for an owner of the value's type, which lets generic code copy elements (see
"Arrays of trait objects of a trait parameter").

A derived type whose component is a runtime trait object of a trait of
another module is allocated with a type specification, as a further report
does with `allocate(MyType :: arr(1))` for a `class(AbsType)` array: the
verifier checks the contracts of a struct signature's member types in the
struct's own scope, where its components are declared, not in the scope
that uses the type (`traits_runtime_component_allocate_01`).

Trait-array module variables and pointers, a structure constructor value for a
trait-array component, MOLD allocation, an array SOURCE, a polymorphic
`class(T)` SOURCE that is not a trait object, assignment of an array value
to owners, assignment to a section,
explicit-shape and assumed-size trait arrays, polymorphic or
vector-subscripted actuals, forwarding to a dummy of another contract and
trait arrays of generic messages are diagnosed as not implemented.
MOVE_ALLOC of owners is not implemented either and is not yet diagnosed: it
currently fails with an internal error.
`traits_runtime_array_01` passes whole arrays, strided and reversed sections,
explicit-shape, allocatable, component and rank-two arrays, forwards them,
updates elements through a defining receiver and calls the reported message
statically and through a view; `traits_runtime_array_02` compiles the
reported module separately. `traits_runtime_array_owner_01` allocates owners
of two element types in the reported `intent(out)` message, called statically
and through a view, reallocates one through an `intent(inout)` dummy, and
checks their cleanup, also with `--detect-leaks`.
`traits_runtime_array_section_01` passes sections of owners, of a component
and of a borrowed dummy, of ranks one and two, to read-only and defining
dummies and through a view of a message, also with `--detect-leaks`.
`traits_runtime_array_component_01` allocates, passes, assigns and finalizes
the reported component in each kind of containing object, also with
`--detect-leaks`. `continue_compilation_traits_12` checks the diagnostics.

### Arrays of trait objects of a trait parameter

A trait parameter `{Trait :: U}` of a generic type or procedure (E1) can
declare arrays of its trait objects, as #18485 does:

```fortran
type, sealed :: Vector{Trait :: U}
    class(U), allocatable :: elements(:)
contains
    procedure, pass :: append
end type Vector

subroutine append(self, item)
    type(Vector{U}), intent(inout) :: self
    class(U), intent(in) :: item
    class(U), allocatable :: old(:)
    integer :: n, i
    if (.not. allocated(self%elements)) then
        allocate(self%elements(1), source=item)
        return
    end if
    n = size(self%elements)
    allocate(old(n), source=self%elements(1))
    do i = 2, n
        old(i) = self%elements(i)
    end do
    deallocate(self%elements)
    allocate(self%elements(n + 1), source=item)
    do i = 1, n
        self%elements(i) = old(i)
    end do
end subroutine append
```

They are the runtime trait arrays above, borrowed assumed-shape dummies and
allocatable owners (dummies, locals and components), whose element type is
`class(U)`, a `TraitObjectType` of the binder (`runtime_trait_declared_type`).
Each instance substitutes the bound trait's contract for the binder, so
`Vector{IShape}`'s component is an allocatable array of `IShape` trait
objects, and its elements dispatch, `v%elements(i)%area()`, are inquired,
passed to `class(IShape)` dummies, copied to `class(IShape)` owners and
inspected with SELECT TYPE through such a copy, as those of any trait array
of `IShape` are; intrinsic assignment of a structure with a `Vector{IShape}`
component copies its elements. Their elements share one dynamic type
(TD-46): `Vector{IShape}` holds squares or rectangles, and appending a value
of another type stops the program in the element assignment.

Inside the generic the trait is unknown, so an array of `class(U)` is
allocated only with a scalar `class(U)` SOURCE, an owner, a view or an
element of another `class(U)` array, which gives the elements its dynamic
type; its elements are assigned `class(U)` values of that type (the
extension above), copied to
`class(U)` owners and passed to `class(U)` dummies; and the array, a section
of it or an element is passed to `class(U)` dummies of other generics, also
forwarding `U` as their trait parameter, `count_items{P}(a(2:))`. A type
specification, a concrete SOURCE, and an array of a derived type or of
another trait passed to a `class(U)` array dummy are diagnosed: "an array of
class(p) can only be allocated with a scalar trait object of class(p) as the
source", "an array of type(a) cannot be passed to an array dummy of
class(p)"; so is a `class(P)` array passed to an array dummy of a named
trait. MOLD and an array SOURCE are diagnosed as not implemented yet, as for
named traits. Called with a concrete array, a generic procedure's `class(P)`
array dummy borrows it like any trait array dummy, `count_items{IShape}(plain)`
for `type(Square) :: plain(4)`, or infers `P` from a trait array,
`swap_ends(rects%elements)`.

A generic message called through trait objects is compiled once as an
erased copy whose `class(P)` objects are trait objects of the descriptor it
receives (E10). Their headers have a slot count that the descriptor gives
only at run time, so an array of them has no descriptor layout yet: a
`class(P)` array in the erased copy, or in a generic that the copy passes
`P` on to, is diagnosed as "arrays of trait objects of the trait parameter
'p' are not implemented yet in a generic message called through trait
objects"; so is a variable of a generic type with such an array component,
`type(Vec{P}) :: v` for a `Vec{Trait :: P}` with `class(P), allocatable ::
items(:)` (a scalar `class(P)` component there still fails with an internal
error, #18507). The erased copy is compiled in the implementing module whatever
calls exist, so the diagnostic is given there even if the program only calls
the message statically, `cont%resolve{IClient}()` on a `type(Container)`:
a generic procedure that reaches a `class(P)` array cannot yet implement a
trait's message with trait parameters. Other generics are not affected.

`traits_trait_param_array_01` grows `Vector{IShape}` of squares and of
rectangles with an allocatable component and `Vector{ILogger}` of two logger
types with `append`, dispatches through their elements, copies them out with
a generic `get` and inspects the copies with SELECT TYPE, reallocates a
vector with another element type, assigns a structure with a vector
component, and calls generic procedures with `class(P)` array dummies,
locals and an allocatable `intent(out)` dummy, also with `--detect-leaks`;
`traits_trait_param_array_02` stops when a circle is appended to a vector of
squares, and its `run` reference test checks the extension warning and the
run-time error; `continue_compilation_traits_trait_param_array` and `_02`
check the diagnostics.

### Associate names of trait objects

An ASSOCIATE name can be associated with a scalar runtime trait object, as a
further report does with an element of a trait array:

```fortran
class(ITrait), allocatable :: objs(:)
allocate(MyType :: objs(2))
associate( obj => objs(2) )
end associate
```

The selector is a designator: an element of a trait array, an owner, a
component, a view or another associate name. The associate name is a
borrowed view of the selector's payload with its witness, as the associate
name of a SELECT TYPE on a view is: an `Association` variable of the view
type bound, when the ASSOCIATE statement executes, to an identity
`TraitProject` of the selector's view. Its messages dispatch as the
selector's would; it is definable when the selector is, so a defining
message updates the selector's own object. It is passed to a view dummy as
the selector would be.
Nothing is copied, allocated or finalized. An associate name of a trait
array, or of an expression such as a function result or a parenthesized
selector, is diagnosed as not implemented. `traits_runtime_associate_01`
associates names with elements of an owner and of a component, a scalar
owner, a component, a view dummy and another associate name, and
`traits_associate_01` checks the diagnostics.

### Optional and allocatable arguments

Non-generic messages preserve ordinary optional-argument presence and
allocatable intrinsic array descriptors. An unallocated allocatable actual is
still present when passed to an optional allocatable dummy. Optional dummies
can be omitted, supplied by keyword, or forwarded from another optional dummy.
The required-argument restrictions on borrowed trait views and ordinary
polymorphic derived-type arguments remain unchanged, as do the generic-message
restrictions.

The shared optional-argument pass lowers the trait declarations, normalized
slot interfaces, witness adapters and implementations to matching explicit
presence flags. It also supplies those flags at both function and subroutine
trait calls; no backend-specific optional dispatch is needed. Abstract
interfaces remain bodyless, while the implementation performs ordinary
allocatable INTENT(OUT) entry cleanup. Adapters only forward their descriptors,
so allocations, reallocation and bounds are visible to the caller.

`traits_allocatable_interface_01` and `traits_optional_01` check retained
interface consistency with per-pass verification. `traits_runtime_allocatable_01`
checks rank-two allocation, lower bounds, allocated and unallocated INOUT
actuals, absent/present optional forwarding, receiverless calls and a
function with a nonfirst receiver. Each has a standard inheritance oracle.
These paths support the complete DeAdamsSolver migration, including
`IProblemSetup` and `IOrbitIntegrator` optional allocatable outputs.

### Explicit-shape array arguments

A message that is not generic may also take explicit-shape arrays, whose
bounds are specification expressions that can depend on its other dummies,
such as `y(neqn)` of a user's solver interface, whose right-hand side is a
receiverless runtime message:

```fortran
abstract interface :: IRhsFunc
   subroutine sfunc(x,y,yp)
      real(8), intent(in)  :: x
      real(8), intent(in)  :: y(:)
      real(8), intent(out) :: yp(:)
   end subroutine sfunc
end interface

abstract interface :: ISolver
   subroutine integrate(self,rhs,neqn,y,t,tout,relerr,abserr,iflag)
      type(itself), pass, intent(inout) :: self
      class(IRhsFunc), intent(in)       :: rhs
      integer                           :: neqn, iflag
      real(8)                           :: t, tout, relerr, abserr
      real(8)                           :: y(neqn)
   end subroutine integrate
end interface
```

`sfunc` marks no receiver, so it is receiverless (TD-36): its implementations
bind it with `nopass`, and its slot takes the view as a private `intent(in)`
dispatch argument, so the read-only `rhs` view calls it. Its `intent(out)`
array `yp` is an assumed-shape array as above, which the view's INTENT does not
make read-only. `integrate` takes `y(neqn)` and its scalars without INTENT.

An explicit-shape array has the element types and attributes of the
assumed-shape arrays above and any INTENT, and it is passed by data, as in an
ordinary call. The slot's interface keeps its bounds, which refer to the slot's
own dummies also after the view of a receiverless message is put before them,
and the witness adapter passes the data on unchanged to the implementation,
which declares the same shape. The actual is associated with the dummy by
sequence: a contiguous actual is passed in place, and a noncontiguous one, such
as a strided or reversed section, a matrix row or a block of a fixed-size,
allocatable or assumed-shape array, is copied into a contiguous temporary
before the call and, unless the dummy is `intent(in)`, back after it. The
`array_passed_in_function_call` pass does this for `TraitSubroutineCall` and
`TraitFunctionCall` through their slot interfaces exactly as for ordinary
calls, so a `neqn` smaller than the actual uses the first `neqn` elements of
the sequence. The actual of an `intent(inout)` or `intent(out)` explicit-shape
array is checked as that of an assumed-shape one. Explicit-shape arrays of
generic messages and assumed-size arrays (`y(*)`) remain outside the runtime
slot surface: a trait with such a message has no runtime contract, and using it
as a view is diagnosed as not implemented.

`traits_runtime_solver_01` runs these interfaces with a forward Euler solver
and two right-hand sides. Through read-only borrowed and owning views, the
derivative is written into the caller's arrays and into strided and reversed
sections of them. `integrate` runs on the concrete solver statically, through
an owning `class(ISolver)` and through a borrowed `intent(inout)` view, with
whole arrays, strided and reversed sections of fixed-size and assumed-shape
arrays and a shorter `neqn`, and returns `t` and `iflag` through their omitted
intents. `traits_runtime_solver_01_legacy` runs it with
`--legacy-array-sections`, which does not change how a section is passed.
`traits_runtime_solver_01_oracle` checks the same calls with standard
CLASS; LFortran does not yet copy a noncontiguous section back from the
explicit-shape dummy of a type-bound procedure, so it is registered for
GFortran only. `traits_runtime_solver_separate_01` compiles the interfaces, a
contract-only consumer and the providers separately.
`traits_runtime_explicit_shape_01` calls receiverless messages whose bounds
refer to the dummies after the view, with a character array with a lower
bound, a 2-D block and a function argument that is only copied in, and bounds
computed from other dummies for integer, logical and complex arrays, through
owners and a borrowed view. The reference test
`traits_runtime_solver_mod.F90` compiles the reported module, unchanged, with
`-c`, and the diagnostics are checked by
`continue_compilation_traits_explicit_shape`. `array_section_37` checks the
copy of ordinary calls, also with `--legacy-array-sections`.

### Array results

A message that is not generic may return an array of any rank whose elements
are of an intrinsic integer, real, complex or logical type of any kind, or of
character of a constant length. The result is either allocatable, with a
shape that the implementation chooses, or of explicit shape, with bounds that
are specification expressions of the message's other dummies, such as `x(n)`
or `x(size(v))`, or constants:

```fortran
abstract interface :: ISamples
   function samples(self) result(x)
      type(itself), pass, intent(in) :: self
      real(8), allocatable :: x(:)
   end function samples
   function window(self, n) result(x)
      type(itself), pass, intent(in) :: self
      integer, intent(in) :: n
      integer :: x(n)
   end function window
end interface
```

A reference `view%samples()` through a borrowed view, an owner (also an
allocatable trait component), a trait pointer or a `CLASS IS` associate name is an array-valued function reference
like any other (TD-39): it can be assigned, printed, passed as an actual
argument, be an operand of an array expression or the selector of an
ASSOCIATE, and its lower bounds are one. Semantics gives the
`TraitFunctionCall` the result type of the slot's interface with its dummies
replaced by the actual arguments, as `handle_return_type` does for an ordinary
call, so the bounds of `x(n)` are those of the actual `n` in the caller.

The result crosses the slot as it crosses an ordinary call whose function
returns an array. `subroutine_from_function` makes it the last argument of the
slot's interface, of the witness adapters and of the provider's
implementations, and the verifier compares that lowered dummy with the
message's result. `array_struct_temporary` evaluates a reference that is part
of an expression into a temporary, as for a function that is not elemental,
and `subroutine_from_function` turns each remaining `TraitFunctionCall` into a
`TraitSubroutineCall` that passes an allocatable variable of the calling scope
for the result. That variable is deallocated before each call of a message
with an allocatable result, so that the provider allocates it, or allocated
with the bounds of the call's type for an explicit-shape result. An
allocatable target of an assignment, of the same character length if its
elements are characters, takes the result over with its shape and lower
bounds of one, as a move; the variable is otherwise deallocated when its
scope ends, so no result is leaked. `array_op` and `implied_do_loops` keep a
call of a message that is not elemental whole, so its array arguments are
never indexed element by element, also when its result is scalar.

An ELEMENTAL message applied to array arguments, such as
`p(:) = obj%pfloor(p(:))` or `call v%raise(x)`, is expanded element by element
exactly like an elemental type-bound procedure: semantics gives the
`TraitFunctionCall` the shape of its first array argument, and
`array_struct_temporary` and `array_op` treat it as an elemental
`FunctionCall` (a `TraitSubroutineCall` as an elemental `SubroutineCall`), so
the slot is called once per element with the receiver fixed; the result is
neither an array result nor a scalar evaluated once, and every call that
`subroutine_from_function` sees is scalar. A target that overlaps an argument is assigned from a temporary that
holds the whole result. `traits_runtime_elemental_01` and
`traits_runtime_elemental_02` are a user's program with and without a generic
constructor interface; `traits_runtime_elemental_03` covers elemental
functions and subroutines, several array arguments and scalar-array mixes,
ranks one and two, strided sections, overlapping targets, expressions,
reductions, WHERE, explicit-shape dummies and every kind of receiver, each
with a standard oracle; `traits_runtime_elemental_separate_01` compiles a
contract-only consumer separately.

`traits_runtime_array_result_01` returns an allocatable `real(8)` array of
data-dependent size through borrowed views, owners, a component owner, a trait
pointer and a `CLASS IS` associate name, in assignments to allocatable and
fixed-size targets, `SIZE`, reductions, array expressions, array constructors
and a loop. `traits_runtime_array_result_02` covers integer, real, complex and
logical results of non-default kinds, a constant-length character result and
ranks one to three. `traits_runtime_array_result_03` covers explicit-shape
results with constant bounds, bounds from scalar and array dummies, a
parameter and a module variable and a lower bound of zero, additional array
and scalar arguments, a receiver after another dummy, an `intent(inout)`
receiver and a receiverless message. `traits_runtime_array_result_04` uses the
results as actual arguments, in elemental intrinsics, ASSOCIATE, DO WHILE and
WHERE, through a parent trait and through a view formed from a polymorphic
object. `traits_runtime_array_result_05` is a user's module whose derived type
owns the object through an allocatable trait component, `x%p%method(n)`
returning an array of size `n`. Each has a standard inheritance oracle,
registered for GFortran. `traits_runtime_array_result_separate_01` compiles
the trait, the provider and a contract-only consumer, which calls the messages
through an owner component, separately. `traits_runtime_array_expression_01`
checks a scalar message with an array argument in array expressions. The
results that remain outside the slot surface are diagnosed by name (see the
next section).

### Derived-type, polymorphic and allocatable results

A message that is not generic may also return a derived type, polymorphic or
not, an allocatable scalar of an intrinsic type, an allocatable
deferred-length character, and an allocatable or explicit-shape array of a
derived type or of `class(Base)` elements:

```fortran
abstract interface :: ISomeTrait
   function method(self, string) result(res)
      type(itself), pass, intent(in) :: self
      character(*), intent(in) :: string
      class(*), allocatable :: res
   end function method
end interface
```

A reference `c%method("x")` through a borrowed view, an owner (also an
allocatable trait component), a trait pointer or a `CLASS IS` associate name
is a function reference like any other (TD-40): its result can be assigned,
also to a variable of another declared type, allocated from with `SOURCE=`,
passed as an actual argument, be the selector of a SELECT TYPE or ASSOCIATE
construct, or be the result of another function, as in `res = c%method("x")`
in a function whose result is `class(*), allocatable`. Its dynamic type is the
one the implementation gave it, also a type that only the provider declares.

The result crosses the slot as the result of an ordinary function of its type
crosses a call. `subroutine_from_function` makes it the last argument of the
slot's interface, of the witness adapters and of the provider's
implementations; for an allocatable scalar of an intrinsic type, whose
ordinary functions keep their result, it does so only for the slot and its
adapters, and an adapter assigns its provider's result to that argument. A
reference evaluates into a variable of the calling scope of the result's
declared type, whose derived type the slot's lowered result declares; an
allocatable one is deallocated before each call and when its scope ends. An
assignment `res = c%method("x")` to an allocatable variable of the same
declared type, which no argument of the call may alias, passes the variable
itself for the result: the adapter's `intent(out)` deallocates, and so
finalizes, its previous value on entry, and the provider allocates the new
one, of whatever dynamic type, as in an ordinary call. The result becomes the
variable's value and is not finalized separately, as with an ordinary
function whose result LFortran returns into the variable. Any other target is
assigned from the variable, so a `class(*)` variable can receive an
allocatable integer result and `i = c%count(i)` reads `i` before it is
replaced. Semantics evaluates a SELECT TYPE selector that is a trait call
into a temporary, as for an ordinary function reference.

`traits_runtime_polymorphic_result_01` is a user's trait whose message returns
`class(*), allocatable` results of an integer, a `real(8)`, characters of
lengths that depend on an assumed-length argument (including zero), a derived
type and an extension of it, through all of the receivers above.
`traits_runtime_polymorphic_result_02` covers allocatable integer, `real(8)`
and deferred-length character results, derived-type results with and without
allocatable components, `class(Base)` results whose dynamic type changes
between calls, and derived and `class(Base)` arrays, also assigned to targets
of other declared types, to targets that are not allocatable and to targets
that are actual arguments of the same call. Both run without leaks under
`--detect-leaks`, and each has a standard inheritance oracle, registered for
GFortran; the oracles avoid a few GFortran 16 defects with polymorphic results,
which their comments name. `traits_runtime_polymorphic_result_separate_01`
compiles the trait, the provider, which declares an extension that only it
knows, and a contract-only consumer separately.

Results that remain outside the slot surface are diagnosed by name, as
`continue_compilation_traits_array_result` checks:

- "runtime dispatch of trait method 'samples' with a pointer result is not
  implemented yet";
- "... with a trait-object result ...", for a `class(ITrait)` result;
- "... with an unlimited polymorphic array result ...", for a
  `class(*), allocatable :: x(:)` result;
- "... with a finalizable derived-type result that is not allocatable ...",
  for a result of a type with a final procedure (or a component that has one)
  that would be finalized after the statement that references it;
- "runtime dispatch of generic trait method 'twice' with an array result is
  not implemented yet", and "... with an allocatable result ..." for a generic
  message.

### Procedure arguments

A message that is not generic may take dummy procedures and procedure
pointers, whose interfaces may take trait views themselves (TD-42). A
dependency-injection container registers factories that receive the
container as a view of its parent trait:

```fortran
abstract interface :: IResolver
   function resolve(self, key) result(res)
      type(itself), pass, intent(in) :: self
      character(*), intent(in) :: key
      class(*), allocatable :: res
   end function resolve
end interface

abstract interface
   function ifactory(c) result(res)
      import; implicit none
      class(IResolver), intent(in) :: c
      class(*), allocatable :: res
   end function ifactory
end interface

abstract interface, extends(IResolver) :: IContainer
   subroutine register(self, key, factory)
      type(itself), pass, intent(inout) :: self
      character(*), intent(in) :: key
      procedure(ifactory), pointer, intent(in) :: factory
   end subroutine register
end interface
```

The `register` slot of `class(IContainer)` takes the pointer after its
receiver and the key, and the witness adapter passes it on unchanged, with
the calling convention of an ordinary procedure pointer dummy, so the
implementation stores it, calls it as `factory(self)` from inside `resolve`
and finds a disassociated pointer disassociated. Dummy procedures
(`procedure(iface) :: f`, also OPTIONAL) and procedure pointers with
INTENT(OUT) or INTENT(INOUT), which the implementation sets or swaps, are
passed in the same way. Generic messages do not take dummy procedures yet.

`traits_runtime_procedure_argument_01` is a complete container: a `Problem`
registers factories through a `class(IContainer)` argument of its own
trait's message, the factories return integers, reals, characters and a
derived type, one of them resolves other keys through the view it receives,
and the container is used as an owner, a borrowed view and a trait pointer.
`traits_runtime_procedure_argument_02` covers function and subroutine
messages with dummy procedures, an optional dummy procedure and procedure
pointers set and swapped by the implementation.
`traits_runtime_procedure_argument_separate_01` compiles the contracts, the
provider of the container and of the problem and a contract-only consumer,
which registers its own factory and keeps the container in an allocatable
trait component, separately. Each has a standard inheritance oracle, and
`continue_compilation_traits_procedure_argument` checks the conformance
diagnostics.

## Scalar allocatable ownership, slots and results (R2)

A local, module, saved local, or BLOCK entity can own one scalar value:

```fortran
type(Box) :: box
class(IValue), allocatable :: object, copy
allocate(Box :: object)           ! default initialization
deallocate(object)
box%value = 17
allocate(object, source=box)      ! intrinsic initialize-copy
copy = object                    ! independent owned payload
print *, observe(copy)           ! borrow; no ownership transfer
deallocate(object, copy)
```

`SOURCE=` and intrinsic assignment accept exact nonpolymorphic concrete derived
values with visible nominal conformance, polymorphic `class(T)` objects whose
declared type conforms, which are copied with their dynamic type (see "Trait
objects formed from polymorphic objects"), or an already formed view/owner of
the same contract. Ordinary concrete constructors and concrete function results use
the existing result-storage/lifetime machinery. `MOLD=` selects the concrete
type and witness but **does not copy values**; typed allocation likewise applies
ordinary default initialization. `allocated` and explicit deallocation observe
the normal unallocated state. Allocatable components are copied deeply, whereas
pointer components retain association with their original targets.

Assignment captures a complete intrinsic RHS snapshot before finalizing the
old value, including self-assignment and RHS expressions reading the LHS.
SOURCE and snapshot capture copy values without invoking component-defined
assignment. Intrinsic assignment then invokes component-defined assignment
where required, on the actual destination rather than the snapshot.
Inherited component assignment resolves the concrete overriding binding;
ordinary polymorphic components retain dynamic dispatch through their binding.
This initialization policy also applies recursively to derived-type array
components: freshly allocated elements are not finalized, while replacing a
live component finalizes its old value before releasing that storage.
An unallocated source component also destroys the old allocated component,
including its nested owned storage, before making the destination unallocated.
An array of an extended type finalizes each level in order: that level's own
rank-appropriate FINAL, its components, then its parent array. Parent array
finalizers retain the array's shape despite the enclosing child element stride.
Same-type assignment retains the outer allocation; a changed dynamic type
replaces it. Both cases replace the selected witness from the RHS, even when
two conformances have the same concrete nominal type. Copying or forwarding an
already formed view never consults the receiver's visible implementations.
Finalization belongs to the dynamic concrete payload, not to each view.
Live destruction finalizes allocated concrete components recursively; snapshot
disposal releases the same component storage without invoking user finalizers.
Storage-only cleanup at image termination applies to the whole enclosing value,
not just to components or variables with an ALLOCATABLE declaration, and to
live owners declared directly in the main program, or in a module when leak
detection releases module storage. As for ordinary allocatables, explicitly
SAVEd main-program variables and SAVE variables of procedures are not released.
Unsaved owners are cleaned up on normal procedure and BLOCK exit. No
main-program/image-termination finalization guarantee is added.

Scalar `class(I), allocatable` dummies share the caller's actual allocation slot
for IN, OUT, INOUT and unspecified INTENT. All four are invariant: an actual
must be allocatable and have the same canonical declared trait contract.
Renamed imports are equivalent; child/composed contracts, concrete allocatables
and nonallocatable views are not allocation slots of the parent contract.
INTENT(IN) permits `allocated` on an unallocated actual, and borrowing once
allocated, but not allocation, assignment or deallocation. INTENT(OUT) finalizes
and deallocates the old actual before the first executable statement, and may
return without allocating. Nested calls forward the original slot without
copying a header. Callee scope exit never destroys a dummy's allocation.
Optional, VALUE and BIND(C) slots, and PURE dynamic OUT-entry cleanup, remain
explicit semantic NYIs.
Completed procedure effects include OUT-entry cleanup, including calls through
an explicit procedure-variable interface. A trivial scalar-result body does
not make that dynamic cleanup side-effect-free. Readonly IN inquiry remains
usable in PURE procedures and through their declared pure interfaces.

Scalar functions returning `class(I), allocatable` return one owned value.
The existing `function_result_scope` and `subroutine_from_function` passes put
it in a caller-owned slot of the innermost using executable construct. The
result is excluded from callee local destruction, including early RETURN.
Immediate readonly borrowing lasts through the call; assignment and SOURCE
initialization make independent values. The result is then finalized, even
after an owning assignment. Moving it unconditionally into the user destination
would omit an observable FINAL and is not permitted. Pointer-component
association remains shared, including observable FINAL effects on its target.
Several references are evaluated once each and survive until the whole using
construct completes, including an IF or DO header.

Scalar results evaluated repeatedly inside an implied-DO or an ordinary array
expression are retained separately until that original construct completes.
The late result pass appends `TraitRetain` after each consumer, transferring
its header into a scope-local `TraitOwnerList` and clearing the reused slot.
Conditional result-bearing arms are lowered to real branches first, preserving
lazy evaluation and the enclosing construct's lifetime. These compiler-owned
stores are not source-language trait arrays or components.

A result variable may start unallocated and may be inspected with `allocated`
within its function; a successful nonpointer return requires a defined value.
A function reference is a value without the ALLOCATABLE attribute, even when
its result variable has that attribute (F2018 8.5.3 Note 1). It therefore cannot
be an allocatable dummy actual, for direct or indirect calls alike
(15.5.2.6p2). A direct `allocated` inquiry requires a variable. Invalid borrowing
or copying of an unallocated result terminates with an allocation-state
diagnostic instead of reading a null header. PURE
and non-Fortran-ABI trait results are not implemented because their dynamic
lifecycle effects and calling conventions have not been established.

Trait arrays other than assumed-shape dummies, pointer results, general
ASSOCIATE views and `move_alloc` remain unsupported. Allocation currently accepts one object and one concrete
type/SOURCE/MOLD choice, without STAT, ERRMSG or other options; unsupported
options are rejected rather than ignored. Allocation failure terminates, including
failure while initializing/copying owned components. Owning operations in PURE
procedures are rejected because the contract does not promise pure dynamic
lifecycle effects. Executable BLOCK and ASSOCIATE bodies obey the same policy,
including nested owner assignment and explicit or implicit cleanup.
Ordinary allocation cannot take a trait owner or borrowed view as SOURCE or
MOLD: conversion to ordinary CLASS (including `class(*)`) or concrete storage
is not implemented and is rejected before lowering.

`traits_runtime_04` is the unchanged owning-value acceptance program.
`traits_runtime_owning_01` through `_13` cover fresh initialization, MOLD,
typed allocation, nested finalizers, pointer association, self/overlap,
concrete results, completed attributes, component-defined assignment and bounded lifetimes.
`traits_runtime_owning_separate_01` copies through a contract-only consumer
compiled before its providers, and checks alternate selected conformances,
same-spelled distinct nominal types, callback linkage and exact explicit
deallocation boundaries. The allocation-failure CTests inject failure at every
hidden allocation of an array/string-containing payload in normal, fast and
leak-detection modes. The debug-mode hooks delegate to the original allocator
so allocation failure injection does not bypass leak tracking.
`traits_runtime_slot_01` checks all intents, nested forwarding, pointer/deep-copy
behavior and exact dynamic FINAL counts. `_slot_02` checks completed attributes,
renamed/re-exported contracts, readonly inquiry, and early-return ownership.
`_slot_03` checks the same allocation-slot convention through procedure pointers
and procedure dummies, including ordinary optional arguments.
`_slot_04` and its standard oracle preserve PURE readonly slot inquiry through
nested BLOCK/ASSOCIATE bodies and procedure arguments.
`traits_runtime_result_01` retains exact FINAL counts and payload scribbling for
direct borrowing, owner assignment, nested forwarding and SOURCE initialization.
`_result_02` adds pointer-target effects, multiple references, IF/DO construct
boundaries, early RETURN, loop reuse, and native invalid-result-state gates.
GFortran 16 skips FINAL for a directly borrowed allocatable result; that known
limitation does not change the required F2018 7.5.6.3p5 lifetime. The separate
`_result_01_oracle` covers its passing assignment/SOURCE portions, without
weakening the extension's direct-borrowed-result checks.
Standard CLASS oracles are separate; the more demanding nested oracle is
GFortran-only while legacy CLASS assignment finalization remains incomplete.

### Independently compiled factories

An ordinary explicit interface can publish an allocatable trait factory:

```fortran
interface
    function make_value(choice) result(object)
        import IValue
        integer, intent(in) :: choice
        class(IValue), allocatable :: object
    end function
end interface
```

The provider can keep its unrelated concrete types, conformances and FINAL
procedures private. Callers require only the contract. Imported explicit
interfaces retain the same source calling convention when their ASR linkage
state becomes `ExternalUndefined`; this is not a second return ABI.
The selected witness and concrete nominal lifecycle travel in the owned value,
without asking the consumer to rediscover an implementation.

Procedure pointers, procedure dummies and procedure-pointer components can use
these imported factory interfaces. Their types retain canonical contract
references visible in the declaring or expression scope, including after
optional-argument, array-argument and hidden-result lowering.
`traits_runtime_result_03` covers re-exports and nested scopes along those paths.

The unchanged `traits_runtime_07` gate exercises subroutine OUT factories,
not function results. `traits_runtime_factory_01` separately exercises genuine
function results, immediate borrowing, independent copies, SOURCE construction,
nested forwarding, dynamic-type replacement and precise private FINAL calls.
Its native driver freezes the provider archive, hides its module files, and
then compiles the consumer and late driver with only contract/consumer modules.
Both runtime selection orders observe 17 and 29, and the archive hash is checked
after client compilation, linking and execution. Normal/fast native CTests and
their complete source-archive fixture closure are registered.

## Scalar allocatable trait components

Ordinary derived types can contain scalar owning trait components:

```fortran
type :: Holder
    class(IValue), allocatable :: item
end type
```

Components start unallocated and support assignment, typed/SOURCE/MOLD
allocation, `allocated`, explicit deallocation, allocation-slot dummy arguments,
typed NULL molds and concrete SELECT TYPE inspection. Nested member calls such
as `object%item%value()` borrow the selected payload without changing its witness.
Readonly containing objects cannot define or deallocate their owner components.
Pointer components and arrays of trait objects remain outside this slice;
an array of an ordinary containing derived type is different and is supported.
Structure constructors may omit an owner component, give it `null()` or give
it a value (see "Structure constructors" below). VALUE dummies of containing
types and coarray components are not implemented yet. SEQUENCE, BIND(C) and
union types cannot own trait components because they have no fixed storage
layout for them.

Containing-object assignment snapshots its source before replacing allocatable
components. It gives each replacement fresh storage and preserves the source's
selected methods. Component-defined assignment sees the newly initialized
destination, not the previously allocated payload. Self-assignment preserves
values while still performing the required cleanup. Destruction recurses through
nested and inherited components, including INTENT(OUT), constructor-result
lifetimes, ordinary scope exit and storage-only program teardown.

When finalizing the variable can run a final subroutine, the whole value of
expr is first copied into storage that the variable's finalization cannot
reach (F2023 7.5.6.3 finalizes the variable after expr is evaluated). That
copy is defined without defined assignment and released without finalization,
so a final subroutine that changes or deallocates its own components cannot
change the value being assigned, as in `x = x`. Function results owning trait
components are released after the statement that references them, as F2023
9.7.3.2 requires for allocated components of function results.

The lifecycle rules follow Fortran 2023 10.2.1.3 and 7.5.6.2-3. In particular,
containing-object self-assignment deallocates/recreates an allocated component
and finalizes its old payload. Fortran 2018's wording differed for finalization
of such subobjects. Some GFortran configurations also omit finalization during
direct polymorphic dynamic-type replacement; those observations are retained as
reference limitations rather than weakened trait expectations.

Owned-component assignment, results and cleanup have unchecked dynamic
lifecycle effects, just like standalone owners. PURE procedures cannot perform
those operations or own local component storage without an effect guarantee.
Assigning to or deallocating through a pointer to a containing object counts,
because it defines or destroys the target's owned components; pointer
association does not. So do `MOVE_ALLOC` of arrays of containing objects,
which deallocates an allocated TO, and temporaries of such types other than
function results, such as the result of `RESHAPE`, `PACK` or an array
constructor. Every
procedure whose body performs such an operation is neither side-effect free
nor deterministic, so a PURE caller rejects it. A defined assignment is judged
by its procedure instead. Readonly PURE observation remains supported when the
contract's message is PURE. That includes a PURE message of a type that owns
runtime trait objects, such as one with a `class(IOtherTrait), allocatable`
component: the witness adapter recovers its receiver from the view with
`TraitReceiver`, the borrowed payload itself rather than a temporary, so the
adapter keeps the message's PURE effects (`traits_runtime_pure_owner_01`).

A procedure also has these effects when it calls one that has them, however
the bodies are ordered. Once every body of the unit exists, including
contained procedures and instantiations, `ASR::TraitLifecycleSummary` collects
each procedure's calls: ordinary and type-bound calls (including overrides an
extension visible here declares), defined assignments and operators, trait
slots and calls in specification expressions. It solves them as a fixpoint,
so recursion is covered, and the effect flags of every procedure that reaches
lifecycle effects are cleared. Procedures loaded from module files are
analyzed through their bodies; their own compilation already cleared their
flags. A callee known only through an interface (an external, dummy or
pointer procedure, a deferred binding, an override of a binding of a module
type compiled elsewhere, an impure trait slot) has unknown effects unless the
interface is pure: it keeps its flags, but a PURE procedure that reaches it is
rejected, as it would be had the callee been analyzed first. A PURE procedure
that reaches an impure procedure only through ordinary effects such as PRINT,
when the bodies are in the opposite order, is still accepted, as before. Once
the whole unit has been verified, the verifier recomputes the summary for the
procedures compiled in the unit and requires their flags to retain every
effect they are known to reach. The summary only sees an unresolved or
malformed reference as unknown effects; the verifier reports the reference.

`MOVE_ALLOC` of arrays of containing objects moves the array and finalizes only
the old payloads of TO. The scalar lowering copies FROM and then deallocates
it, which would finalize the payloads it moves, so `MOVE_ALLOC` of a scalar
containing object, polymorphic or not, is diagnosed as not implemented yet, and
the verifier rejects that lowering for it. Array-by-data specialization keeps
the descriptor arguments of a procedure that names runtime trait storage, such
as a procedure taking an array of containing objects or the helper of `PACK`:
the trait contracts, slot procedures and inspection types it imports into its
own scopes would not be visible from a specialized copy.

A containing type can be a generic or template argument, adopt another trait
and be inspected by SELECT TYPE. An instantiation recomputes these effects
from its own locals and body; instantiating a PURE generic procedure with such
a type is diagnosed. Types built in scopes that cannot see a component's
contract, such as a structure constructor, an array constructor type-spec, a
SELECT TYPE guard or an adoption in a client module, import that contract.

`traits_runtime_component_01` through `_09` cover scalar/nested lifecycles,
fresh defined assignment, constructors, imported private contracts, renamed
separate modules, array-element owners, single receiver evaluation and generic
methods. `_10` checks finalization during containing-object assignment, `_11`
fresh destinations, function results and structure constructors, and `_12` the
effects of holder copies through ordinary and pointer dummies. `_13` and `_14`
cover generic and template instantiation, adoption and SELECT TYPE views, the
latter from scopes that cannot see the component's contract.
`_15` combines a final subroutine of the containing type with a component
type's defined assignment: neither runs for the copy of the expression, the
variable's own component is assigned after finalization and the payload's in
a fresh default-initialized payload. `_16` keeps procedures that call later
procedures with these effects valid outside PURE code, and keeps PURE
procedures valid that reach only harmless defined assignments or readonly
observation. `traits_runtime_component_03_oracle` supplies a standard Fortran
counterpart for the interface/copying operations without relying on
reference-compiler finalization omissions. `continue_compilation_traits_02`
collects the readonly, PURE, constructor, `move_alloc`, temporary and PURE
instantiation diagnostics, including PURE procedures that reach the effects
through later, recursive, contained, type-bound, dummy, defined-assignment and
generic calls. `traits_component_loaded_pure_01` and `_02` check PURE callers
of procedures loaded from a separately compiled module, which reach the effects
through a later procedure and a dummy procedure. `_17` passes arrays of
containing objects to procedures of a client module that imports only the
types, which allocate, assign, inspect, copy in a BLOCK, PACK, `MOVE_ALLOC`
and deallocate them, and `continue_compilation_traits_03` collects the
diagnostics for `MOVE_ALLOC` of scalar, polymorphic and nested containing
objects.

### Structure constructors

A default structure constructor gives a trait component a value, positionally
or by keyword, with the semantics of an allocatable component (F2018 7.5.10):
the component becomes an independent copy of the value, as by intrinsic
assignment to an owner, and an unallocated owner leaves it unallocated
(TD-41):

```fortran
type :: MyType
    class(ITrait), allocatable :: tobj
end type
...
class(*), allocatable :: res
class(ITrait), allocatable :: obj
res = MyType(obj)             ! unallocated component if obj is unallocated
x = MyType(tobj=Circle(2.0))  ! a value of a conforming type
y = MyType(x%tobj)            ! the trait component of another object
```

The value can be anything that owner assignment accepts: an owner, a view
dummy, a trait pointer, a `CLASS IS` associate name, a trait component, a
function result returning an owner, a value of a conforming nonpolymorphic
type, or a `class(T)` object of a conforming declared type, which is copied
with its dynamic type. A trait object of a combination gives a value to a
component of one of its traits. Mutating the original afterwards does not
change the component, and messages through `x%tobj` dispatch to the copy. The
constructor works in assignments, including to `class(*)` allocatables,
`ALLOCATE` with `SOURCE=`, actual arguments, array constructors, nested
constructors and ASSOCIATE selectors, also for types with several trait
components, ordinary components and parent types. It behaves like the
equivalent user-defined constructor (a generic named like the type whose
function assigns its `class(ITrait)` argument to the component), except that a
constructor assigned to a variable copies straight into the variable's
component, so there is no function result to finalize afterwards. A
constructor that the compiler builds in a temporary keeps its copies there
until the temporary is reused or its scope ends, when they are finalized.
A value that does not conform, a value that is not a derived type, an array,
a `class(*)` object, and a combination formed from a polymorphic object are
diagnosed, and PURE procedures cannot construct such values.

Semantics keeps each value as a borrowed view of the component's trait: a
`TraitBorrow` of an owner or pointer, projected if needed, or a `TraitPack` of
a concrete or polymorphic value. The `class_constructor` pass lowers the
constructor to one `TraitAssignment` per trait component, which copies the
view like owner assignment, guarded by `allocated` when the view borrows an
allocatable owner, whose unallocated state deallocates the component instead.

`traits_runtime_constructor_component_01` gives every kind of value, compares
the results and FINAL counts with those of the equivalent user-defined
constructor, checks independence and covers the usage contexts, including the
`class(*)` function result of the original report. `_02` covers several trait
components, combinations and their projections, ordinary components, type
extensions, a value that reads its target and copies released in a loop.
`_separate_01` compiles the contract, a consumer and the provider of the
conforming types separately. The standard oracles `_01_oracle` and
`_02_oracle` use an abstract type and are registered for GFortran, which
shares instead of copying a polymorphic data source of an allocatable
component in a structure constructor; they therefore give polymorphic values
only to the user-defined constructor, and the full counterpart of `_01`, with
its FINAL counts, was checked against Flang.
`continue_compilation_traits_constructor_component` collects the diagnostics.

## Persistent scalar pointer views (R3)

Rank and corank eligibility is checked before pointer/owner initialization.
Unsupported trait coarrays are diagnosed at the declaration and removed during
error recovery, so a subsequent `USE` cannot import invalid pointer storage.
`NULL(MOLD=...)` retains the mold's declared contract, including for an
allocatable mold. Pointer assignment permits the same nominal
child-to-parent and equivalent-anonymous-contract projections as non-null
pointer values, but not unrelated contracts or strengthening. Mold-less
`NULL()` takes its type from the pointer context. Pointer `INTENT(IN)` actuals
obey the same projection checks; `MOLD` does not bypass them.
An allocatable MOLD must be a variable, not an allocatable-result function
value or a parenthesized expression. The variable may be unallocated or readonly:
MOLD does not define it or change its allocation state.

Scalar `class(I), pointer` variables support association to concrete TARGET or
POINTER storage, allocatable TARGET owners, and pointers with the same contract
or a known nominal child contract:

```fortran
type(Box), target :: object
class(IValue), pointer :: view => null(), alias => null()
view => object
alias => view
nullify(view)
```

Each pointer has its own nonowning descriptor. `alias` still designates `object`
after `view` is nullified or reassociated, and sees later updates to that target.
Neither pointer scope exit nor association changes copy or finalize the payload.
The usual Fortran target-lifetime rules apply: a pointer does not prolong the
life of an automatic variable, temporary, or deallocated owner.

Pointer dummies support all intents. OUT/INOUT association changes affect the
actual pointer; IN protects association, not the target. An IN pointer dummy
may also receive an eligible nonpointer TARGET or a pointer with a known
nominal child contract. Defining pointer dummies remain invariant.
`associated` checks association
and, with a target argument, payload identity. Disassociated dynamic calls are
diagnosed at runtime. Saved descriptors retain association across calls.
PURE procedures obey the ordinary base-object restrictions on pointer
association and pointer-dummy actuals. Their polymorphic pointer dummies cannot
have INTENT(OUT); the PURE association controls use INTENT(INOUT).

Semantics emits `TraitAssociate` rather than copying an ownership header.
The LLVM descriptor contains a three-word prefix and its own inline method
slots, passed by address to pointer dummies. It has no separately allocated wrapper that could escape a
callee or be shared accidentally by independent aliases. `TraitBorrow` supplies
an associated pointer's borrowed view, including the `intent(inout)` view of its
target, retaining its selected witness.

`traits_runtime_pointer_01` covers unrelated implementations, aliases, returned
OUT association, saved descriptors, PURE controls, null inquiry, owner borrowing
and exact owner finalization. Its standard-Fortran oracle is GFortran-only:
ordinary CLASS association inquiry on allocatable targets has a pre-existing
LFortran lowering failure. `traits_runtime_pointer_separate_01` also compiles a
contract-only consumer before its providers, then checks forwarding against a
frozen provider archive in normal and fast modes.
Pointer results, allocation/deallocation through
trait pointers, pointer components and arrays of trait objects remain
subsequent work.

## Named parent projections (R3)

A named child view can weaken to any declared nominal parent, including members
of named combinations and transitive or diamond paths. Compatible independent
message origins remain nominally distinct even when they share a callable slot.
Equal signatures alone never allow a conversion to an unrelated trait, and a
parent view cannot strengthen to a child.

```fortran
abstract interface, extends(IValue + ILabel) :: ICombined
end interface
class(ICombined), pointer :: combined
class(IValue), pointer :: parent
! After combined is associated with a live target:
parent => combined
```

Projection retains the original payload address, concrete lifecycle and
provider-selected implementation. It neither searches imports for another
implementation nor changes association of the source pointer. Borrowed
arguments, persistent pointer association, readonly pointer dummy arguments,
and `associated(parent, child)` use the same checked nominal relation.
Disassociated pointers project to disassociated pointers; dereferencing a
borrowed pointer or owner still requires a live target or allocation.

Owning assignment and SOURCE/MOLD allocation can copy through a parent view.
The copy has independent owning storage and retains the selected provider's
parent witness and concrete lifecycle. Allocatable dummy slots remain invariant
for **every** intent, as do defining pointer dummy slots: these are storage
associations, not value projections. A concrete value can erase directly to a
parent through a visible child conformance. Runtime-ineligible extra child
messages do not prevent an eligible parent subset from being used.

Semantics emits `TraitProject` with an explicit source-slot map for the target
contract, after `TraitBorrow` when a value borrow is required. Verification
proves the nominal weakening and checks every retained slot origin. LLVM copies
the common prefix and selected method addresses into the target descriptor.
These addresses refer to the original provider's typed adapters, which may
recover the receiver only through its concrete prefix. They cannot depend on
the original view's larger method layout. Projection needs no heap allocation,
parent-table link or reference counting. Serialization, verification and
externalization preserve these proofs independently of consumer imports.

`traits_runtime_05` checks a contracts-only consumer against a frozen provider
archive and physically hidden implementation module. Importing an alternative
implementation affects fresh erasure, not existing projected views or owning
copies. `traits_runtime_06` checks diamond/coalesced origins and exact receiver
addresses. `traits_runtime_projection_01` checks nullable and readonly pointer
arguments, returned aliases, deep copies and exact finalization through parent
views; `_02` checks eligible subsets of runtime-ineligible children.
Concrete SELECT TYPE is described below; generic runtime methods remain a
separate subsequent stage.

## General anonymous runtime combinations (R3)

`class(A+B)` denotes an anonymous conjunction of the original nominal contracts,
not a new named trait or a structural signature. It is available wherever a
supported scalar runtime view, pointer, allocatable entity, dummy, or allocatable
result can be declared, including explicit interfaces and function prefixes.

```fortran
class(IValue + ILabel), pointer :: forward => null()
class(ILabel + IValue), pointer :: reverse => null()
class(IValue + ILabel), allocatable :: owner
! concrete has visible explicit conformance to both contracts:
forward => concrete
reverse => forward
owner = reverse
```

Order and repetition do not change the contract. Redundant ancestors normalize
through declared ancestry: `A+A` is `A`, and `Child+A` is `Child` when `Child`
extends `A`. Independent same-signature requirements are not discarded; their
nominal origins remain obligations even when their callable slot coalesces.
A named `Child` extending `A+B` remains distinct from `A+B`: knowing its parents
never establishes the child. Renamed imports and separately compiled
declarations compare original nominal identities, with deterministic slot order.
Fresh concrete construction must prove every requirement and diagnose
disagreeing implementations of a coalesced message.

An existing view may weaken to **any guaranteed subset conjunction**, including
one declared only in a client compiled after its provider. Both `A+B+D -> A+B`
and named `Child -> A+B` work without exposing private provider modules,
rebuilding providers, or specializing their bodies. The view's selected method
addresses and concrete lifecycle are copied directly; alternate conformances
visible in the client affect only fresh concrete erasure, never a received view.
No unrelated trait is discovered from a possible dynamic concrete type.

Each descriptor owns exactly its declared method-slot storage. Pointer
association copies that storage rather than a pointer to a temporary method
table. Consequently aliases survive return of a projection helper, source
reassociation and NULLIFY while their actual Fortran target remains alive.
Saved pointers follow the same protocol. Owning copies allocate independent
payload and descriptor storage, preserve the chosen methods, and retain the
existing snapshot/finalization and function-result lifetimes. Projection
allocates neither a cache entry nor a separately managed method table.

Allocation-slot dummies remain invariant for **all intents**. Defining pointer
slots are invariant too; readonly pointer target association can weaken.
Independently declared `A+B` and `B+A` slots are equivalent, but a named child
or stronger conjunction is not a weaker conjunction's allocation/defining
pointer slot.

`traits_runtime_08` checks reversed/duplicate syntax, direct construction,
borrowing, NULL-IN, saved pointers and exact receiver addresses.
`traits_runtime_combination_01` and its native `--combinations` gate compile the
provider first, archive it, physically hide its staged source and private
modfiles, then compile late reordered clients. Both different concrete layouts,
diamonds, independent origins, non-first PASS, NOPASS, selected alternatives,
all slot intents, surviving aliases and exact FINAL counts are checked; provider
archive/object/module hashes are checked at each boundary.
`_02` checks owning combinations, subsets, prefixed and indirect results,
repeated/conditional retention, saved owners and BLOCK cleanup. `_03` checks
opposite import orders, same-spelled distinct original traits, agreed coalesced
bindings and zero-method conjunctions. Standard Fortran controls remain separate
because `class(A+B)` is an extension, not GFortran syntax.

## Concrete SELECT TYPE inspection (R3)

Scalar pointer views, allocated owners, borrowed `intent(in)` and
`intent(inout)` views, and genuine owning function selectors support concrete
derived-type guards:

```fortran
type(Cell), target :: first, second
type(Cell), pointer :: expected
class(IValue), pointer :: view
expected => first
view => first
select type (concrete => view)
type is (Cell)
    if (.not. associated(expected, concrete)) error stop
    view => second
    concrete%n = 23 ! Still defines first, not second.
class default
    print *, concrete%get_value()
end select
```

`TYPE IS` uses exact concrete nominal identity, including kind specialization,
not layout, unqualified spelling, or the selected trait implementation.
Same-spelled derived types in different modules remain distinct. `CLASS IS`
uses only the concrete derived type's real extension chain. A concrete parent
need not implement the declared trait. Exact guards take precedence; otherwise
the most-specific matching class guard wins, independently of source order.
Once a guard has narrowed the view to an ordinary concrete `CLASS(Parent)`,
nested `TYPE IS` and `CLASS IS` guards must name that type or a real extension
of it. An unrelated nested guard is diagnosed at its source keyword, before
any narrowing association is constructed.
`CLASS DEFAULT` retains the selector's declared contract and selected method
slots. With no matching guard and no default, no block executes.

The selector is evaluated once. Its full selected descriptor is captured without
copying or finalizing the payload. Reassociating the original pointer does not
retarget the associate name. Inspection never reconstructs conformance or
changes dispatch through the original view, including named-parent projections
and anonymous combinations. A separately compiled inspector needs the contract
and the concrete guard declarations, not the implementation modules.

An associate name has **neither POINTER nor ALLOCATABLE**, even when its selector
does. It has TARGET only when its selector is a variable with TARGET or POINTER.
`associated(expected, concrete)` above is valid; reversing those arguments is
not. Allocation-slot actuals, pointer reassociation, and `nullify(concrete)` are
invalid. The name preserves source definability: a nonpointer INTENT(IN) borrowed
selector and an expression selector cannot be modified, including through
components, defining actual arguments, nested inspection, or input statements;
an INTENT(INOUT) borrowed selector can.
Defining I/O specifiers are included: `INQUIRE` outputs (including `IOLENGTH`),
`IOSTAT`, `IOMSG`, `SIZE`, `ID` on data transfers, and `NEWUNIT`. Internal-file
output and I/O implied-do indices also require definable associations.
Input-only `UNIT`/`FILE` specifiers and `INQUIRE(IOLENGTH=...)` output-list
expressions can still read a readonly selector.
POINTER, INTENT(IN) protects the original pointer association, not its target;
target mutation through inspection is permitted subject to ordinary PURE
restrictions. Pointer association to an eligible concrete target retains that
target, never an escaping temporary inspection wrapper.

An owning function selector is retained until its innermost using construct
completes, including RETURN, EXIT, CYCLE, and GO TO. Inspection neither adds an
extra FINAL nor finalizes the result before the selected block. An unallocated
owner or disassociated pointer terminates with an explicit state diagnostic
before any matching/default decision, even when the construct has no default.

A trait name in TYPE IS is diagnosed, because a trait is not a type; in
CLASS IS it queries conformance, as described in the next section. Intrinsic
guards, selectors that are runtime trait arrays or their elements,
pointer components, pointer results and unrestricted generic methods are
not added by this scalar slice. Parameterized implementation declarations remain
part of the separate generic-derived-type work; inspection reuses the existing
concrete kind-specialized metadata rather than introducing another type system.

`traits_runtime_inspection_01` checks nominal identity, concrete ancestry and
specificity. `_02` checks exact target identity, descriptor reassociation,
attributes, nested aliases, PURE contexts and owning cleanup. `_03` checks
11 evaluations and exactly 11 FINAL calls with payload sum 382, including early
exits. `_04` checks construction of distinct kind-parameter guards against a
trait selector; its GFortran oracle checks actual equal-layout kind
specializations. The corresponding ordinary LFortran CLASS(*)-pointer/PDT
execution is not covered by this trait slice.
The inspection modes of `traits_runtime_factory_01.py` and
`traits_runtime_result_02.py` check frozen providers/contract-only consumers and
five invalid-state paths in normal and fast CTest configurations.

The registered standard controls are GFortran-only, independently checking
association and result lifetime. Primary Fortran 2023 11.1.3.3, 11.1.11.2 and
19.5.1.6 specify these association rules. GFortran currently accepts a
NULLIFY-associate-name negative contrary to those rules and rejects the
same-spelled/different-module twin guards as overlapping. The portable nominal
control therefore uses distinct names; neither limitation weakens the trait
tests or their required diagnostics.

### Conformance queries in SELECT TYPE

A `CLASS IS` guard can name a trait. It matches when the dynamic type of the
selector conforms to that trait or to a trait extending it (TD-11):

```fortran
function describe(object) result(r)
    class(*), intent(in) :: object
    integer :: r
    select type (x => object)
    type is (Plain)
        r = 0
    class is (IScaled)          ! IScaled extends IValue
        r = x%scaled(2)
    class is (IValue)
        r = x%value()
    class default
        r = -1
    end select
end function
```

The selector can be a trait object (a view, owner, pointer or component), a
`class(*)` object or an ordinary `class(Base)` object. The conformances
declared with a type are recorded in its runtime metadata: those adopted by
`implements(...)` in its definition, including those an extension inherits
from its parent's definition with its own overrides, and the implementation
blocks of the type's own module. They are found even where that module is not
used, for example by a consumer that uses only the contracts module and
receives its objects from a factory. A retroactive conformance declared in
another module is found only where it is visible under the rules of TD-07.
Combined and separate compilation find the same conformances. A trait object
always conforms to the traits its own contract implies: such a guard matches
without a lookup and projects the selected view, keeping the implementations
the object was formed with, even when the conformance that formed it is not
visible here.

Inside the guard the associate name is a `class(ITrait)` view that borrows
the payload of the selector without copying, finalizing or rebinding it. It
keeps the dynamic type, so a nested SELECT TYPE can inspect it further, and
calls the messages of `ITrait` through the implementations of the conformance
found. It is definable exactly when the selector is: through an `intent(in)`
selector, calling a message with an `intent(inout)` receiver is diagnosed like
any other definition of a readonly association.

Concrete guards keep the standard rule: TYPE IS first, then the most specific
CLASS IS type. Only when no concrete guard matches are the trait guards tried.
Among those that match, a guard naming a child trait beats guards naming its
ancestors, and between unrelated traits the first in source order wins. With
guards `IParent`, `IOther` and `IChild` (extending `IParent`), in that order,
a type conforming to all three selects `IOther`, and one conforming only to
`IParent` and `IOther` selects `IParent`; no fixed order of the guards
expresses this. CLASS DEFAULT comes last. A guard naming a trait twice, a trait
guard on an array selector, and a trait that has no runtime view (a type set,
or a trait that can only be used as a generic constraint) are diagnosed. Combinations such as `CLASS IS (A + B)` are not supported.

`traits_runtime_conformance_query_01` checks each kind of selector, inherited
conformances with overrides, nested inspection and the associate name of a
selector without one; `_02` checks the precedence, including the guard order
above; `_03` checks borrowed definable and readonly views and FINAL counts;
`_04` checks a retroactive conformance in a third module, with and without
its module, and a trait object formed with one its inspector cannot see. The contract-only consumer of
`traits_runtime_conformance_query_separate_01` is compiled before the
provider of the private types it inspects, under `--separate-compilation`.
The GFortran oracles `_01_oracle` to `_03_oracle` express the subset that
single inheritance can, with abstract parent types in place of traits, and
`continue_compilation_traits_01` and `_02` check the diagnostics.

## Trait objects formed from polymorphic objects

A polymorphic `class(T)` object forms a trait object of `ITrait` when its
declared type `T` conforms to `ITrait` (TD-38): nominally through `implements`,
also when `T` is abstract or inherits the adoption from an ancestor, or through
a visible retroactive conformance. Such objects are the passed object of a
type-bound procedure, `class(T)` dummies, allocatable and pointer variables,
`CLASS IS` associate names, and components and array elements of these kinds:

```fortran
type, implements(IStep) :: Euler
    real(8) :: h = 0.5d0
contains
    procedure :: step => euler_step
    procedure :: run => euler_run
end type
type, extends(Euler) :: TracedEuler
contains
    procedure :: step => traced_step
end type
...
subroutine euler_run(self, y)
    class(Euler), intent(inout) :: self
    real(8), intent(inout) :: y
    call advance(self, y)    ! advance takes class(IStep), intent(inout)
end subroutine
```

The trait object keeps the payload's dynamic type. Each of its methods calls
`T`'s type-bound binding of the message through ordinary dynamic dispatch, so
`call t%run(y)` on a `TracedEuler` runs `traced_step` through the
`class(IStep)` view, and `SELECT TYPE` on the view selects `TracedEuler`. The
results are those of the equivalent program in which `IStep` is an abstract
type that `Euler` extends. A binding of a retroactive conformance that is not
`T`'s type-bound procedure of the message's name, such as a plain procedure
named in an `implements` block, cannot be overridden and calls that procedure.
An abstract `T` dispatches through its deferred bindings. A type that does not
conform is rejected even if some of its extensions do (select such an
extension with `SELECT TYPE` first), as are `class(*)` objects. A sealed type
has no extensions, so its class objects form trait objects with its ordinary
witness.

All three forms are supported:

- A borrowed `intent(in)` or `intent(inout)` view designates the original
  object, with the definability rules of the other views: a message whose
  receiver is `intent(inout)` modifies the original object.
- `p => e` associates a `class(ITrait), pointer` with a `class(T)` target or
  pointer, which it designates with its dynamic type until it is reassociated.
- `allocate(o, source=e)` and intrinsic assignment `o = e` to a
  `class(ITrait), allocatable` owner copy the whole object of the dynamic type,
  including the components of its extensions, into independent storage, which
  is later finalized and deallocated as an object of that type, as ordinary
  polymorphic `ALLOCATE(SOURCE=)` and assignment are. `MOLD=` from a
  polymorphic object is diagnosed as not implemented.

Generic resolution accepts such an object for a view dummy in its conformance
tier, as it accepts a value of a conforming type, so a generic procedure, or a
generic named like a type that is then not its structure constructor, calls a
specific taking `class(ITrait)`. A specific taking `class(T)` itself is an
exact match and is preferred. `class(*)` objects never match.

Combinations (`class(A + B)`) formed from a polymorphic object and traits
whose runtime contract has generic methods are diagnosed as not implemented.
Because the methods are found through the dynamic type's ordinary type-bound
procedure table, a view formed in a module compiled before an extension of
`T` runs the extension's overrides.

A borrowed view of a class object is a `TraitPack` of the class designator
with a *polymorphic witness* of `T`, whose `trait_lifecycle` is polymorphic. The
unit forming the view owns this witness, as it owns the witness of a
combination, so neither the contract nor the provider of `T` needs to know
about it. Its adapters recover the receiver with `TraitReceiver` as an ordinary
`class(T)` object of the payload's dynamic type and call the binding with that
object as the passed object and dispatch object of an ordinary type-bound call.
LLVM stores the class object's own vptr and data address in the view. The
lifecycle of a polymorphic witness takes the payload's vptr and copies,
assigns, finalizes and releases through the dynamic type's vtable, as ordinary
polymorphic allocation does. The verifier admits a class payload only with a
polymorphic witness of exactly its declared type, or with the ordinary witness
of a sealed type; it checks that the declared type conforms and that each
adapter dispatches through the declared type's binding of its slot's message
or calls the procedure that the conformance binds, and it rejects polymorphic
witnesses for concrete owning copies and typed allocation.

`traits_runtime_polymorphic_source_01` forms views from the passed object of a
type-bound procedure, `class(Euler)` dummies, allocatable variables, `CLASS IS`
associate names of an owner and of an ordinary class object, allocatable and
pointer components, array elements and an abstract declared type, and checks
overrides, mutation through `intent(inout)` views, `SELECT TYPE`, and a
retroactive binding that is not type-bound. `_02` associates pointers with
`class(Euler)` targets and pointers and copies such objects into owners,
checking copy independence, the extension's allocatable component and exact
FINAL counts of both levels of the dynamic type. `_03` dispatches a
receiverless (NOPASS) message, a named non-first PASS receiver and a
character result to overrides. `_04` resolves function and subroutine
generics, an `intent(inout)` view and a generic named like a type for class
objects.
`traits_runtime_polymorphic_source_separate_01` compiles the contract, a
consumer that uses only the contract, the provider type and its extension in
another module separately, in that order. Each has a standard inheritance
oracle (`_oracle`); the oracle of `_02` is registered for GFortran only, since
LFortran finalizes an unallocated `class(T), allocatable` variable in ordinary
intrinsic assignment.

## Compiler representation

Three ASR symbol kinds preserve the semantic distinction from templates:

- `Trait` explicitly distinguishes universal contracts from intrinsic type
  sets. It owns the source `Function` or generic `Template` signatures of its
  messages, whose receiver is the dummy `Variable` with `pass_attr` `Pass`
  (`ASRUtils::trait_message_receiver`), and parent references for
  universal traits, or a finite list of concrete numeric member types. An
  inline set is a private `Trait` owned by its defining `Template`, referenced
  by exactly one binder's `TraitConstraint` there. This structural ownership,
  not a generated-name convention, distinguishes it from a named declaration.
- `TraitConstraint` connects a generic type parameter to a trait and to the
  normalized abstract procedures used when checking its body.
- `TraitImplementation` records a resolved type's complete nominal conformance and its
  procedure witnesses, including passed-object adaptation.

`Struct::trait_obligations` records declaration adoption, including inherited
obligations. Abstract types can lack completion records; concrete types cannot.
Verification checks the inherited obligation set, complete nominal evidence,
signature compatibility, and agreement with the effective ordinary binding.
`Struct::is_sealed` is checked both when declaring an extension and by ASR
verification. Both fields are serialized, rather than inferred from names,
layouts, or LLVM types.

A trait parameter `{Trait :: P}` is a binder whose `TypeParameter` has the
`deferred_attr` `TraitParameter`. Within the generic, `class(P)` is a
`TraitObjectType` whose contract is the binder itself, and `class is (P)` is a
`TraitConforms`/`TraitDiscover` pair whose contract is the binder, without
witnesses. The shared instantiator binds `P` to the `TraitObjectType` of the
argument trait's runtime contract and replaces the binder in these types and
queries with that contract, adding the retroactive witnesses that the
semantic phase records for the instance; a forwarded `P` is replaced by the
caller's binder. A conformance constraint `P :: U` is a `TraitConstraint` of
`U` whose trait is the binder `P` and which has no requirements. A `type(U)`
value converted to `class(P)` is a `TraitDeferredPack` of that constraint,
which the instance packs with the conformance selected where it was checked.
The erased copy of a generic message with trait parameters erases each
binder to a trait descriptor instead: its `TraitErasure` parameter has no
contract and no operations, the entry has a trailing descriptor dummy
`__descriptor_<P>` of type `TraitDescriptorType(P)` per binder, after any
dictionary dummies, and the shared instantiator replaces the binder in
`class(P)` types and queries with that dummy, `type_name{P}` with a
`TraitDescriptorName` of it, and the `TraitDescriptor` of a forwarded binder
with the dummy itself (see "Generic messages with trait parameters through
trait objects").

Constrained generic procedures use the existing `Template` carrier and shared
type/symbol substitution and body-instantiation machinery. A normalized
requirement has its receiver as the first argument of its internal signature:
normalization moves the declared receiver there, typed as the constrained
binder, and keeps the order of the other dummies; a receiverless message gets
a private dispatch-context argument there instead, which is not a receiver.
Its complete function type is rebuilt from the normalized arguments and
result, so dependent character lengths and array bounds use `FunctionParam`
indices of the normalized order. Declaration copying
remaps dependent bounds and initializers after all local declarations exist;
dummy spelling and symbol-table iteration order do not affect the copied
references. Host-associated declarations and uncopied nominal types retain
their original identities. Specialization
resolves the witnesses into ordinary concrete procedure calls before backend
lowering.
Numeric restrictions have no invented receiver. Each operation records an
abstract restriction function and a complete family of small, concrete,
one-operation witness functions in the owning template. Verification checks
each member exactly once, substituted argument/result kinds, and the operation
itself—not merely a plausible function signature. The generic's loops,
assignments and control flow are not cloned for all members.

Body-discovered requirements are closed over forwarding edges in the pending
binding worklist before any specialized body is copied. Numeric cache identity
uses the canonical generic, scope, and type substitutions, not the still-growing
witness list. Only selected concrete witnesses enter executable scopes, through
the existing symbol/body instantiator. Complete proofs and bound forwarding
bodies survive module serialization; clients do not depend on private proof
functions being exported by producer objects.

A constraint's requirement for a generic message is a generic requirement: a
`Template` owned by the constrained generic, whose fresh binders carry the
message's nominally equivalent constraints and whose function is the
normalized message, with the constrained receiver first. Fresh compiler names
cannot capture a binder of the enclosing generic. Each tuple of method type
arguments the body uses is published, like a numeric restriction, as one more
requirement of the same member: a bodyless specialization of that function
whose copies of the binder declarations record the type arguments. Calls in the
body name that specialization. Specialization binds the generic requirement's
evidence once; each published specialization then selects either a static
adapter to the bound generic implementation specialized for the substituted
type arguments, or, when forwarding, the same specialization of the caller's
generic requirement, published there in the binding worklist. Because the
specializations are part of the serialized constraint, a separately compiled
generic is instantiated without its body being reanalyzed. Verification checks
that a generic requirement copies its message, that each specialization matches
the type arguments it records, and that none is repeated.

A specialization whose type arguments are concrete also records, in its
requirement's `evidence`, the conformance selected for each nominal constraint
of the generic requirement where the body made the call, including a
conformance visible only through a procedure- or `BLOCK`-local `USE`. A
conformance of another module is referenced through a private import in the
specialization itself, so it reaches every client through the module file. The
adapter of each instantiation binds the generic implementation's corresponding
constraints from that record instead of looking up conformances where the
generic is instantiated, and forwarding republishes the record in the caller's
generic requirement. The same type arguments checked with different
conformances are distinct specializations and adapters. A forwarded type
argument records nothing and takes the conformance its caller selected.
The pending body of every specialization carries the conformances selected
for its concrete binders where it was checked, recorded or visible there, and
a forwarding edge composed with it gives each forwarded binder those of the
caller's binder. A `TraitDeferredPack` of a concrete binder becomes a
`TraitPack` with the runtime witness of that conformance, imported where the
body is instantiated, never one looked up there.
Verification checks that each record names a nominal constraint of the generic
requirement and a conformance of its binder's concrete type argument to that
trait binding all of its methods, that every such constraint has exactly one
record, and that a specialization is not repeated with equal records. A
constraint is serialized after the other symbols of its scope, whose symbol
tables its records refer into.

Forwarded signatures and their canonical recursive edges are bound before any
pending bodies are copied. Composing an instantiation uses the original generic
definition and its type/witness substitutions, not a copy of an in-progress
body. Body materialization distinguishes an active dependency from a completed
source; a legitimate empty subroutine is still allowed.

A generic derived type is a `Template` package of its module whose symbol
of the type's name is the definition `Struct`, with `Struct::generic` =
`GenericTypeDefinition` recording the package's binders in order. The package
also owns the binders' constraints, the procedures that depend on the
parameters (a method with its own binders is a nested `Template`), the
initializer generic and the definition's conformances; no code is generated
for it. An instance is an ordinary `Struct` of the module or program that
creates it, with `GenericTypeInstance`: an import of the definition and, for
each parameter, the concrete type, its declaration and the conformance
selected for each universal constraint, all referenced from the instance's
own scope, and the procedure copies its owner made for it. The shared symbol
and body instantiators copy the package into the instance's owner. A generic
requirement that a method's body publishes for the method's own binders is
bound, in each copy, to a static adapter of the evidence's generic
implementation forwarded with the copy's binders. Verification checks that a
definition belongs to its package, that an instance names a definition with
one concrete, visible argument per parameter and its evidence, that its
components are the definition's with the arguments substituted, that a
completed instance records one copy of each package procedure and that its
bindings and conformances use those copies, uniqueness, that no generic type
or instance is extended, and that a program owns the runtime evidence of
generic bindings only for its own instances, through procedure copies that
capture none of its variables, when the evidence of every type argument is a
module's conformance or, recursively, such a conformance of the program
(`asr.verify.trait_witness.program_owner`). Inside a program, its symbols
nested in generic or trait scopes are imported through `ExternalSymbol`s that
name the program, like those of a module.

Conformance metadata belongs to the implementation's module. Adding a
retroactive implementation does not mutate the original imported derived type.
The LLVM backend does not infer conformance or choose trait overloads.

Runtime contracts use `TraitRuntimeContract` and `trait_slot` to retain all
nominal origins, including coalesced messages and shared diamonds. Only
messages have slots: an initializer requirement, recognized by its
`TypeSetConversion` operation in the trait's `operations`, has none.
Explicit anonymous provenance records a normalized, parent-only conjunction;
neither equality nor weakening recognizes generated symbol names.
`TraitWitness` records the selected conformance, typed adapters, liveness
dependencies, and a `trait_lifecycle` reference to the concrete nominal type.
A polymorphic `trait_lifecycle` instead names the declared type of class
objects, whose dynamic type is found through the payload's type metadata
(see "Trait objects formed from polymorphic objects").
Concrete conjunction construction instead records original component witnesses
and reuses the existing binding-agreement and adapter machinery.
`TraitObjectType`, `TraitPack`, `TraitReceiver`,
`TraitFunctionCall`, and `TraitSubroutineCall` make view identity, compiler
borrowing, authorized recovery, and unresolved dispatch explicit. Only symbols
own scopes. The existing frontend adapter builder normalizes receivers; no
separate generic engine or backend conformance search is involved.

`TraitErasure` owns one reusable provider entry and explicit binder/operation
substitutions from its checked template. `TraitDeferredPack` preserves the
source binder and required runtime contract in generic consumers until the
shared instantiator can bind their evidence. Generic slot verification checks
the erased signature against its quantified origins, even when the slot is
referenced before its defining module is visited. Erasure verification checks
binder identity, complete operation coverage, and wrappers that forward the
supplied arguments to their canonical slots.

Owners retain the ordinary `Allocatable` qualifier. `TraitBorrow` explicitly
borrows an allocated owner. `TraitAllocate` distinguishes default initialization
from sourced initialize-copy and preserves the typed allocation's nominal
declaration and selected witness. `TraitAssignment` specifies snapshot-before-
destruction, assignment to the actual LHS, and nonfinalizing snapshot release,
not header assignment. Verification rejects
incompatible/missing evidence, ownership duplication via ordinary assignment or
association, borrowed cleanup, forged null initializers and escaping storage.
AST, binary, module and named/positional ASR text round trips retain these proofs.

`TraitInspect` explicitly converts a borrowed trait snapshot to an ordinary
`class(*)` inspection view. LLVM copies just the concrete vptr and payload
address into that view; it never bitcasts the expanded trait descriptor into an
ordinary CLASS object. An identity `TraitProject` captures all originally
selected slots before inspection. Existing `SelectType` and explicit
`ClassToStruct`/`ClassToClass` casts then use ordinary nominal type metadata.
The `Association` storage category marks once-bound, nonowning data aliases with
their source TARGET/definability facts, independently of POINTER or ALLOCATABLE.
The verifier checks local binding, guarded nominal narrowing, readonly contexts,
and class-guard specificity. Result-scope lowering retains owning selectors
through the whole construct. Backends neither select conformance nor finalize
association storage.

Semantics lowers the trait guards of a SELECT TYPE into the CLASS DEFAULT part
of the ordinary `SelectType`, as an IF chain in source order whose conditions
encode the precedence: a guard's `TraitConforms` query, and the negated
queries of the guards naming traits that extend its trait. Each guard's block
binds its associate name to `TraitDiscover`, a borrowed view of the same query
result, and the verifier requires that block to be entered only under its
matching query. A guard whose trait the contract of a trait-object selector
implies has a true condition and binds a `TraitProject` of the selected view
instead. Both nodes name the ordinary polymorphic selector (the
`TraitInspect` view for a trait object), the runtime contract of the trait,
and the witnesses of the retroactive conformances to it visible at the
statement, one per type. The runtime conformance table of a concrete type,
`ASRUtils::trait_conformance_table`, is the set of witnesses in the type's
declaring scope of conformances of exactly that type declared there; it
survives module files as those witnesses do. LLVM gives every type-info
object a fourth word, the address of the type's table or null, and defines
the table, pairs of a trait identity and a witness table ending in null, in
the object of the module that defines those witnesses. A trait identity is the
address of the trait's descriptor, a link-unique `linkonce_odr` constant named
after the trait's defining scopes that records the slot count of the trait's
runtime contract and its unqualified and qualified names (E10). The runtime function `_lfortran_trait_conformance` searches the table
of the dynamic type; only if it finds nothing are the retroactive witnesses
compared with the exact dynamic type. The view copies the concrete vptr and
payload address of the selector and the lifecycle and methods of the witness
found.

The private owner descriptor has a common three-word prefix (concrete vptr, raw
payload, lifecycle) followed by one method address per declared slot; it is not
the two-word ordinary CLASS allocation. Its size is determined by the verified
contract, not the dynamic concrete type. Witnesses reference immutable
concrete-owned lifecycle descriptors whose helpers default-initialize,
initialize-copy without defined assignment or finalization, assign into prepared
or live storage, destroy a live raw value, and release snapshot storage without
FINAL. The
existing CLASS vptr slots 0/1/2 keep their copy/allocate/finalize contracts.
Slot 3 releases storage without user finalization, and the formerly reserved
prefix at -2 references a separate value-lifecycle family.
Its copy callback explicitly distinguishes prepared versus uninitialized
storage, value capture versus component assignment, and fresh versus live
destinations; its release callback omits user finalization. This propagates
the checked operation into nested dynamic components instead of treating the
legacy live-copy signature as a freshness proof.
Status-less allocation helpers use a stack-local checked proxy of the ordinary
or leak-tracking allocator; no allocator or ownership registry escapes into
payloads. Backends only lower this checked protocol and target layout.
