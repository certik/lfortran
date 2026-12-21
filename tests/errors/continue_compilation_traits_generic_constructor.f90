! Structure constructors with unconstrained generic type parameters.
module traits_generic_constructor_errors
    implicit none

    type :: Holder
        integer :: n
    end type Holder

    type, sealed :: Tuple{T,U}
        type(T) :: first
        type(U) :: second
    end type Tuple

    implements :: Tuple{T,U}
        procedure, nopass :: bad_kw
        procedure, nopass :: bad_kw_explicit
        procedure, nopass :: bad_pos
        procedure, nopass :: bad_pos_explicit
        procedure, nopass :: bad_assign
        procedure :: bad_swap
        procedure :: bad_swap_explicit
        procedure :: bad_holder
        procedure :: valid_clone
    end implements
contains
    function bad_kw() result(res)
        type(Tuple{T,U}) :: res
        res = Tuple(first=2, second="World")
    end function bad_kw

    function bad_kw_explicit() result(res)
        type(Tuple{T,U}) :: res
        res = Tuple{T,U}(first=2, second="World")
    end function bad_kw_explicit

    function bad_pos() result(res)
        type(Tuple{T,U}) :: res
        res = Tuple(2, "World")
    end function bad_pos

    function bad_pos_explicit() result(res)
        type(Tuple{T,U}) :: res
        res = Tuple{T,U}(2, "World")
    end function bad_pos_explicit

    function bad_assign() result(res)
        type(Tuple{T,U}) :: res
        res%first = 2
    end function bad_assign

    function bad_swap(self) result(res)
        type(Tuple{T,U}), intent(in) :: self
        type(Tuple{T,U}) :: res
        res = Tuple(first=self%second, second=self%first)
    end function bad_swap

    function bad_swap_explicit(self) result(res)
        type(Tuple{T,U}), intent(in) :: self
        type(Tuple{T,U}) :: res
        res = Tuple{T,U}(first=self%second, second=self%first)
    end function bad_swap_explicit

    function bad_holder(self) result(h)
        type(Tuple{T,U}), intent(in) :: self
        type(Holder) :: h
        h = Holder(n=self%first)
    end function bad_holder

    function valid_clone(self) result(res)
        type(Tuple{T,U}), intent(in) :: self
        type(Tuple{T,U}) :: res
        res = Tuple(first=self%first, second=self%second)
    end function valid_clone
end module traits_generic_constructor_errors
