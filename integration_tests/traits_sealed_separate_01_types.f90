module traits_sealed_separate_01_my_type
    implicit none

    abstract interface :: ITrait
        function get_val(self) result(r)
            type(itself), pass, intent(in) :: self
            integer :: r
        end function get_val
    end interface

    type, sealed, implements(ITrait) :: Impl
        integer :: v = 0
    contains
        procedure :: get_val => impl_get_val
    end type Impl

    type, sealed :: MyType
        class(ITrait), allocatable :: f
        integer :: calls = 0
    contains
        procedure, public :: my_method
        procedure, public :: total
    end type MyType

contains

    integer function impl_get_val(self)
        type(Impl), intent(in) :: self
        impl_get_val = self%v
    end function impl_get_val

    subroutine my_method(self)
        type(MyType), intent(inout) :: self
        self%calls = self%calls + 1
    end subroutine my_method

    integer function total(self)
        type(MyType), intent(in) :: self
        if (allocated(self%f)) then
            total = self%f%get_val() + self%calls
        else
            total = self%calls
        end if
    end function total

end module traits_sealed_separate_01_my_type

module traits_sealed_separate_01_some_type
    use traits_sealed_separate_01_my_type, only: MyType, Impl
    implicit none

    class(MyType), allocatable :: obj

    type, sealed :: SomeType
        integer :: tag = 7
    end type SomeType

contains

    subroutine init_obj(v)
        integer, intent(in) :: v
        allocate(MyType :: obj)
        select type (obj)
        type is (MyType)
            allocate(obj%f, source=Impl(v))
        end select
    end subroutine init_obj

    subroutine my_procedure()
        call obj%my_method()
    end subroutine my_procedure

    integer function get_total()
        get_total = obj%total()
    end function get_total

end module traits_sealed_separate_01_some_type
