! LFortran traits extension test; GFortran does not accept this syntax.
! Trait declarations (both type-set traits and universal traits) in main
! program scope, with internal generic procedures, static dispatch, and
! runtime dispatch.
program traits_program_scope_01
    implicit none

    abstract interface :: INumeric
        integer(*) | real(*) | complex(*)
    end interface

    abstract interface :: IValue
        function get_val(self) result(r)
            type(itself), intent(in), pass :: self
            integer :: r
        end function get_val
    end interface IValue

    type, sealed, implements(IValue) :: Box
        integer :: v
    contains
        procedure :: get_val => box_get_val
    end type Box

    type(Box) :: b
    integer :: ires
    real(8) :: rres

    ires = double_val(21)
    if (ires /= 42) error stop 1

    rres = double_val(2.5d0)
    if (abs(rres - 5.0d0) > 1.0d-12) error stop 2

    b = Box(7)
    if (read_static(b) /= 7) error stop 3
    if (read_runtime(b) /= 7) error stop 4

    print *, "ok"

contains

    function double_val{INumeric :: T}(x) result(res)
        type(T), intent(in) :: x
        type(T) :: res
        res = x + x
    end function double_val

    function box_get_val(self) result(r)
        type(Box), intent(in) :: self
        integer :: r
        r = self%v
    end function box_get_val

    function read_static{IValue :: T}(x) result(r)
        type(T), intent(in) :: x
        integer :: r
        r = x%get_val()
    end function read_static

    function read_runtime(x) result(r)
        class(IValue), intent(in) :: x
        integer :: r
        r = x%get_val()
    end function read_runtime

end program traits_program_scope_01
