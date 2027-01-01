! Full trait conformance rules (issue #22333):
! - Receiver position and name must match the abstract trait signature.
! - Non-receiver dummy argument names must match by position.
! - ELEMENTAL must match bidirectionally.
! - TARGET on the receiver must match strictly (not covariantly).
! - Implementing binding must be PUBLIC (backing procedure may be PRIVATE).
! - Extensible types require polymorphic class(T) / class(Ancestor) receivers.
! - Inextensible types (sealed, sequence, bind(c)) require non-polymorphic type(T) receivers.
! - Inherited bindings on a sealed child may keep class(Ancestor).

! 1. BasicDisplay example from rules-extension.md: receiver position mismatch.
module traits_conf_basic_display_pos_m
    implicit none
    abstract interface :: IObserver
        subroutine update(self, temperature, humidity, pressure)
            type(itself), pass, intent(inout) :: self
            real, intent(in) :: temperature, humidity, pressure
        end subroutine update
    end interface IObserver

    type, sealed, implements(IObserver) :: BasicDisplay
        private
        real :: temperature = 0.0, humidity = 0.0
    contains
        procedure, pass(self) :: update
    end type BasicDisplay
contains
    subroutine update(temp, self, humidity, pressure)
        type(BasicDisplay), intent(inout) :: self
        real, intent(in) :: temp, humidity, pressure
        self%temperature = temp
        self%humidity = humidity
    end subroutine update
end module traits_conf_basic_display_pos_m

! 2. Non-receiver dummy argument name mismatch ('temp' vs 'temperature').
module traits_conf_arg_name_m
    implicit none
    abstract interface :: IObserver
        subroutine update(self, temperature, humidity, pressure)
            type(itself), pass, intent(inout) :: self
            real, intent(in) :: temperature, humidity, pressure
        end subroutine update
    end interface IObserver

    type, sealed, implements(IObserver) :: BadArgDisplay
        real :: temperature = 0.0, humidity = 0.0
    contains
        procedure, pass(self) :: update
    end type BadArgDisplay
contains
    subroutine update(self, temp, humidity, pressure)
        type(BadArgDisplay), intent(inout) :: self
        real, intent(in) :: temp, humidity, pressure
        self%temperature = temp
        self%humidity = humidity
    end subroutine update
end module traits_conf_arg_name_m

! 3. Receiver name mismatch ('me' vs 'self').
module traits_conf_receiver_name_m
    implicit none
    abstract interface :: IValue
        integer function value(self)
            type(itself), pass, intent(in) :: self
        end function value
    end interface IValue

    type :: Box
        integer :: n = 0
    end type Box

    implements IValue :: Box
        procedure, pass(me) :: value => box_value
    end implements Box
contains
    integer function box_value(me)
        class(Box), intent(in) :: me
        box_value = me%n
    end function box_value
end module traits_conf_receiver_name_m

! 4. Bidirectional ELEMENTAL: elemental implementing non-elemental is rejected.
module traits_conf_elemental_m
    implicit none
    abstract interface :: IScalarOp
        pure integer function eval(self, x)
            type(itself), pass, intent(in) :: self
            integer, intent(in) :: x
        end function eval
    end interface IScalarOp

    type, sealed, implements(IScalarOp) :: BadElem
        integer :: k = 1
    contains
        procedure :: eval => bad_eval
    end type BadElem
contains
    elemental integer function bad_eval(self, x)
        type(BadElem), intent(in) :: self
        integer, intent(in) :: x
        bad_eval = self%k + x
    end function bad_eval
end module traits_conf_elemental_m

! 5. Strict TARGET on receiver (extra target AND missing target both rejected).
module traits_conf_target_m
    implicit none
    abstract interface :: INoTarget
        integer function get(self)
            type(itself), pass, intent(in) :: self
        end function get
    end interface INoTarget

    abstract interface :: IWithTarget
        integer function get_t(self)
            type(itself), pass, target, intent(in) :: self
        end function get_t
    end interface IWithTarget

    type :: ExtraTarget
        integer :: n = 0
    end type ExtraTarget

    implements INoTarget :: ExtraTarget
        procedure :: get => extra_get
    end implements ExtraTarget

    type :: MissingTarget
        integer :: n = 0
    end type MissingTarget

    implements IWithTarget :: MissingTarget
        procedure :: get_t => missing_get
    end implements MissingTarget
contains
    integer function extra_get(self)
        class(ExtraTarget), target, intent(in) :: self
        extra_get = self%n
    end function extra_get

    integer function missing_get(self)
        class(MissingTarget), intent(in) :: self
        missing_get = self%n
    end function missing_get
end module traits_conf_target_m

! 6. PUBLIC binding required; PRIVATE backing module procedure is allowed.
module traits_conf_public_m
    implicit none
    private
    public :: IShow, BadPrivateBinding, GoodPublicBinding

    abstract interface :: IShow
        integer function show(self)
            type(itself), pass, intent(in) :: self
        end function show
    end interface IShow

    type, sealed, implements(IShow) :: BadPrivateBinding
        integer :: n = 1
    contains
        procedure, private :: show => bad_show
    end type BadPrivateBinding

    type, sealed, implements(IShow) :: GoodPublicBinding
        integer :: n = 2
    contains
        procedure, public :: show => good_show
    end type GoodPublicBinding
contains
    integer function bad_show(self)
        type(BadPrivateBinding), intent(in) :: self
        bad_show = self%n
    end function bad_show

    integer function good_show(self)
        type(GoodPublicBinding), intent(in) :: self
        good_show = self%n
    end function good_show
end module traits_conf_public_m

! 7. Extensible type with type(T) receiver in implements block (rejected).
! 8. Inextensible types (sealed, sequence, bind(c)) with class(T) receiver (rejected).
! 9. Valid control: sealed child inheriting class(Ancestor) receiver (accepted).
module traits_conf_poly_m
    use iso_c_binding, only: c_int
    implicit none

    abstract interface :: IVal
        integer function val(self)
            type(itself), pass, intent(in) :: self
        end function val
    end interface IVal

    type :: ExtensibleType
        integer :: n = 0
    end type ExtensibleType

    implements IVal :: ExtensibleType
        procedure :: val => ext_val
    end implements ExtensibleType

    type, sealed :: SealedType
        integer :: n = 0
    end type SealedType

    implements IVal :: SealedType
        procedure :: val => sealed_val
    end implements SealedType

    type :: SeqType
        sequence
        integer :: n
    end type SeqType

    implements IVal :: SeqType
        procedure :: val => seq_val
    end implements SeqType

    type, bind(c) :: BindCType
        integer(c_int) :: n
    end type BindCType

    implements IVal :: BindCType
        procedure :: val => bindc_val
    end implements BindCType

    ! Valid control: sealed child inheriting class(Ancestor) binding.
    type, implements(IVal) :: BaseType
        integer :: n = 1
    contains
        procedure :: val => base_val
    end type BaseType

    type, sealed, extends(BaseType) :: SealedChild
        integer :: extra = 2
    end type SealedChild
contains
    integer function ext_val(self)
        type(ExtensibleType), intent(in) :: self
        ext_val = self%n
    end function ext_val

    integer function sealed_val(self)
        class(SealedType), intent(in) :: self
        sealed_val = self%n
    end function sealed_val

    integer function seq_val(self)
        class(SeqType), intent(in) :: self
        seq_val = self%n
    end function seq_val

    integer function bindc_val(self)
        class(BindCType), intent(in) :: self
        bindc_val = self%n
    end function bindc_val

    integer function base_val(self)
        class(BaseType), intent(in) :: self
        base_val = self%n
    end function base_val
end module traits_conf_poly_m
