module traits_generic_type_reapply_01_mod
    type, sealed :: Tuple{T, U}
        type(T) :: first
        type(U) :: second
    end type Tuple

    implements :: Tuple{T, U}
        procedure :: swapped
        procedure :: swapped_explicit
        procedure :: dup_first
        procedure :: tagged
        procedure :: nested
    end implements

    type :: AltNode{T, U}
        type(T) :: val
        type(AltNode{U, T}), allocatable :: next
    end type AltNode

contains

    function swapped(self) result(res)
        type(Tuple{T, U}), intent(in) :: self
        type(Tuple{U, T})             :: res
        res = Tuple(first=self%second, second=self%first)
    end function swapped

    function swapped_explicit(self) result(res)
        type(Tuple{T, U}), intent(in) :: self
        type(Tuple{U, T})             :: res
        res = Tuple{U, T}(first=self%second, second=self%first)
    end function swapped_explicit

    function dup_first(self) result(res)
        type(Tuple{T, U}), intent(in) :: self
        type(Tuple{T, T})             :: res
        res = Tuple(first=self%first, second=self%first)
    end function dup_first

    function tagged(self, tag) result(res)
        type(Tuple{T, U}), intent(in) :: self
        integer, intent(in)           :: tag
        type(Tuple{integer, T})       :: res
        res = Tuple(first=tag, second=self%first)
    end function tagged

    function nested(self) result(res)
        type(Tuple{T, U}), intent(in) :: self
        type(Tuple{Tuple{U, T}, T})   :: res
        res = Tuple(first=self%swapped(), second=self%first)
    end function nested

end module traits_generic_type_reapply_01_mod

program traits_generic_type_reapply_01
    use traits_generic_type_reapply_01_mod
    implicit none

    type(Tuple{integer, character(len=6)}) :: tup, back
    type(Tuple{character(len=6), integer}) :: sw, sw2
    type(Tuple{integer, integer}) :: dd
    type(Tuple{Tuple{character(len=6), integer}, integer}) :: ns
    type(Tuple{integer, Tuple{character(len=6), integer}}) :: ns_sw
    type(AltNode{integer, character(len=3)}) :: head

    tup = Tuple(first=14, second="String")
    if (tup%first /= 14) error stop
    if (tup%second /= "String") error stop

    sw = tup%swapped()
    if (sw%first /= "String") error stop
    if (sw%second /= 14) error stop

    sw2 = tup%swapped_explicit()
    if (sw2%first /= "String") error stop
    if (sw2%second /= 14) error stop

    back = sw%swapped()
    if (back%first /= 14) error stop
    if (back%second /= "String") error stop

    dd = tup%dup_first()
    if (dd%first /= 14) error stop
    if (dd%second /= 14) error stop

    dd = tup%tagged(99)
    if (dd%first /= 99) error stop
    if (dd%second /= 14) error stop

    ns = tup%nested()
    if (ns%first%first /= "String") error stop
    if (ns%first%second /= 14) error stop
    if (ns%second /= 14) error stop

    ns_sw = ns%swapped()
    if (ns_sw%first /= 14) error stop
    if (ns_sw%second%first /= "String") error stop
    if (ns_sw%second%second /= 14) error stop

    head%val = 42
    allocate(head%next)
    head%next%val = "abc"
    allocate(head%next%next)
    head%next%next%val = 7
    if (head%val /= 42) error stop
    if (head%next%val /= "abc") error stop
    if (head%next%next%val /= 7) error stop

    print *, "ok"
end program traits_generic_type_reapply_01
