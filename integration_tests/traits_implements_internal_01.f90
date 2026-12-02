! A type of a main program that adopts traits, by its definition or by an
! implements statement, or that an implements statement without traits
! names, binds internal procedures of the program; an ordinary type cannot
! (#14918).

module traits_implements_internal_01_contracts
    implicit none

    abstract interface :: IValue
        integer function value()
        end function value
    end interface
end module traits_implements_internal_01_contracts

program traits_implements_internal_01
    use traits_implements_internal_01_contracts, only: IValue
    implicit none

    type, sealed, implements(IValue) :: Adopter
    contains
        procedure, nopass :: value => adopter_value
    end type Adopter

    type :: Stated
    end type Stated

    implements IValue :: Stated
        procedure, nopass :: value => stated_value
    end implements

    type :: Inherent
    end type Inherent

    implements :: Inherent
        procedure, nopass :: value => inherent_value
    end implements

    type(Adopter)  :: a
    type(Stated)   :: s
    type(Inherent) :: n
    class(IValue), allocatable :: v

    if (a%value() /= 7) error stop 1
    if (s%value() /= 8) error stop 2
    if (n%value() /= 9) error stop 3
    allocate(v, source=a)
    if (v%value() /= 7) error stop 4
    deallocate(v)
    allocate(v, source=s)
    if (v%value() /= 8) error stop 5
    print '(a)', "internal procedures bound by trait adopters"

contains

    integer function adopter_value()
        adopter_value = 7
    end function adopter_value

    integer function stated_value()
        stated_value = 8
    end function stated_value

    integer function inherent_value()
        inherent_value = 9
    end function inherent_value
end program traits_implements_internal_01
