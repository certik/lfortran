! The intrinsic module `generics` (`use, intrinsic :: generics`): predefined
! traits, `Hasher`, and intrinsic conformances of the traits proposal.
! `Numeric` is the closed type set of every integer, real and complex type of
! every kind that LFortran supports.
module lfortran_intrinsic_generics
    use, intrinsic :: iso_fortran_env, only: int8, int16, int32, int64, &
        real32, real64
    implicit none
    private
    public :: Numeric, Hasher, Equatable, Hashable, Comparable

    abstract interface :: Numeric
        integer(*) | real(*) | complex(*)
    end interface Numeric

    type, sealed :: Hasher
        private
        ! FNV-1a 64-bit offset basis (0xcbf29ce484222325)
        integer(int64) :: state = -3750763034362895579_int64
    contains
        procedure, pass :: combine => hasher_combine
        procedure, pass :: finalize => hasher_finalize
    end type Hasher

    abstract interface :: Equatable
        elemental function operator(==)(lhs, rhs) result(res)
            type(itself), intent(in) :: lhs, rhs
            logical                  :: res
        end function operator(==)
    end interface Equatable

    abstract interface, extends(Equatable) :: Hashable
        subroutine hash(self, state)
            pass, intent(in)            :: self
            type(Hasher), intent(inout) :: state
        end subroutine hash
    end interface Hashable

    abstract interface, extends(Equatable) :: Comparable
        elemental function operator(<)(lhs, rhs) result(res)
            type(itself), intent(in) :: lhs, rhs
            logical                  :: res
        end function operator(<)
    end interface Comparable

    ! Intrinsic conformances: integer(*)
    implements Hashable + Comparable :: integer(int8)
        procedure :: hash => int8_hash
    end implements integer(int8)

    implements Hashable + Comparable :: integer(int16)
        procedure :: hash => int16_hash
    end implements integer(int16)

    implements Hashable + Comparable :: integer(int32)
        procedure :: hash => int32_hash
    end implements integer(int32)

    implements Hashable + Comparable :: integer(int64)
        procedure :: hash => int64_hash
    end implements integer(int64)

    ! Intrinsic conformances: real(*)
    implements Hashable + Comparable :: real(real32)
        procedure :: hash => real32_hash
    end implements real(real32)

    implements Hashable + Comparable :: real(real64)
        procedure :: hash => real64_hash
    end implements real(real64)

    implements Hashable + Comparable :: real(16)
        procedure :: hash => real128_hash
    end implements real(16)

    ! Intrinsic conformances: logical(*)
    implements Hashable :: logical(1)
        procedure, static :: operator(==) => logical1_eq
        procedure         :: hash         => logical1_hash
    end implements logical(1)

    implements Hashable :: logical(2)
        procedure, static :: operator(==) => logical2_eq
        procedure         :: hash         => logical2_hash
    end implements logical(2)

    implements Hashable :: logical(4)
        procedure, static :: operator(==) => logical4_eq
        procedure         :: hash         => logical4_hash
    end implements logical(4)

    implements Hashable :: logical(8)
        procedure, static :: operator(==) => logical8_eq
        procedure         :: hash         => logical8_hash
    end implements logical(8)

    ! Intrinsic conformances: character(kind=*, len=*)
    implements Hashable + Comparable :: character(kind=*, len=*)
        procedure :: hash => char_hash
    end implements character(kind=*, len=*)

    ! Intrinsic conformances: complex(*)
    implements Hashable :: complex(real32)
        procedure :: hash => complex32_hash
    end implements complex(real32)

    implements Hashable :: complex(real64)
        procedure :: hash => complex64_hash
    end implements complex(real64)

contains

    subroutine hasher_mix(self, bits)
        type(Hasher), intent(inout) :: self
        integer(int64), intent(in)  :: bits
        integer(int64)              :: z
        z = ieor(self%state, bits)
        z = ieor(z, ishft(z, -30)) * (-4658895280553007687_int64)
        z = ieor(z, ishft(z, -27)) * (-7723592293110705685_int64)
        z = ieor(z, ishft(z, -31))
        self%state = z
    end subroutine hasher_mix

    subroutine hasher_combine{Hashable :: T}(self, value)
        type(Hasher), intent(inout) :: self
        type(T),      intent(in)    :: value
        call value%hash(self)
    end subroutine hasher_combine

    function hasher_finalize(self) result(h)
        type(Hasher), intent(in) :: self
        integer(int64)           :: h
        h = self%state
    end function hasher_finalize

    subroutine int8_hash(self, state)
        integer(int8), intent(in)    :: self
        type(Hasher),  intent(inout) :: state
        call hasher_mix(state, int(self, int64))
    end subroutine int8_hash

    subroutine int16_hash(self, state)
        integer(int16), intent(in)    :: self
        type(Hasher),   intent(inout) :: state
        call hasher_mix(state, int(self, int64))
    end subroutine int16_hash

    subroutine int32_hash(self, state)
        integer(int32), intent(in)    :: self
        type(Hasher),   intent(inout) :: state
        call hasher_mix(state, int(self, int64))
    end subroutine int32_hash

    subroutine int64_hash(self, state)
        integer(int64), intent(in)    :: self
        type(Hasher),   intent(inout) :: state
        call hasher_mix(state, self)
    end subroutine int64_hash

    subroutine real32_hash(self, state)
        real(real32), intent(in)    :: self
        type(Hasher), intent(inout) :: state
        if (self == 0.0_real32) then
            call hasher_mix(state, 0_int64)
        else
            call hasher_mix(state, int(transfer(self, 0_int32), int64))
        end if
    end subroutine real32_hash

    subroutine real64_hash(self, state)
        real(real64), intent(in)    :: self
        type(Hasher), intent(inout) :: state
        if (self == 0.0_real64) then
            call hasher_mix(state, 0_int64)
        else
            call hasher_mix(state, transfer(self, 0_int64))
        end if
    end subroutine real64_hash

    subroutine real128_hash(self, state)
        real(16),     intent(in)    :: self
        type(Hasher), intent(inout) :: state
        integer(int64)              :: words(2)
        if (self == 0.0_16) then
            call hasher_mix(state, 0_int64)
        else
            words = transfer(self, words)
            call hasher_mix(state, words(1))
            call hasher_mix(state, words(2))
        end if
    end subroutine real128_hash

    elemental function logical1_eq(lhs, rhs) result(res)
        logical(1), intent(in) :: lhs, rhs
        logical                :: res
        res = (lhs .eqv. rhs)
    end function logical1_eq

    subroutine logical1_hash(self, state)
        logical(1),   intent(in)    :: self
        type(Hasher), intent(inout) :: state
        if (self) then
            call hasher_mix(state, 1_int64)
        else
            call hasher_mix(state, 0_int64)
        end if
    end subroutine logical1_hash

    elemental function logical2_eq(lhs, rhs) result(res)
        logical(2), intent(in) :: lhs, rhs
        logical                :: res
        res = (lhs .eqv. rhs)
    end function logical2_eq

    subroutine logical2_hash(self, state)
        logical(2),   intent(in)    :: self
        type(Hasher), intent(inout) :: state
        if (self) then
            call hasher_mix(state, 1_int64)
        else
            call hasher_mix(state, 0_int64)
        end if
    end subroutine logical2_hash

    elemental function logical4_eq(lhs, rhs) result(res)
        logical(4), intent(in) :: lhs, rhs
        logical                :: res
        res = (lhs .eqv. rhs)
    end function logical4_eq

    subroutine logical4_hash(self, state)
        logical(4),   intent(in)    :: self
        type(Hasher), intent(inout) :: state
        if (self) then
            call hasher_mix(state, 1_int64)
        else
            call hasher_mix(state, 0_int64)
        end if
    end subroutine logical4_hash

    elemental function logical8_eq(lhs, rhs) result(res)
        logical(8), intent(in) :: lhs, rhs
        logical                :: res
        res = (lhs .eqv. rhs)
    end function logical8_eq

    subroutine logical8_hash(self, state)
        logical(8),   intent(in)    :: self
        type(Hasher), intent(inout) :: state
        if (self) then
            call hasher_mix(state, 1_int64)
        else
            call hasher_mix(state, 0_int64)
        end if
    end subroutine logical8_hash

    subroutine char_hash(self, state)
        character(len=*), intent(in)    :: self
        type(Hasher),     intent(inout) :: state
        integer                         :: i, n
        n = len_trim(self)
        call hasher_mix(state, int(n, int64))
        do i = 1, n
            call hasher_mix(state, int(iachar(self(i:i)), int64))
        end do
    end subroutine char_hash

    subroutine complex32_hash(self, state)
        complex(real32), intent(in)    :: self
        type(Hasher),    intent(inout) :: state
        call real32_hash(real(self, real32), state)
        call real32_hash(aimag(self), state)
    end subroutine complex32_hash

    subroutine complex64_hash(self, state)
        complex(real64), intent(in)    :: self
        type(Hasher),    intent(inout) :: state
        call real64_hash(real(self, real64), state)
        call real64_hash(aimag(self), state)
    end subroutine complex64_hash

end module lfortran_intrinsic_generics
