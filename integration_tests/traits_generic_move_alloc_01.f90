module traits_generic_move_alloc_01_m
    implicit none

    type, sealed :: Point
        integer :: x, y
    end type Point

    type, sealed :: List{U}
        type(U), allocatable :: e(:)
        integer :: n = 0
    contains
        procedure, pass :: reserve
        procedure, pass :: append
        procedure, pass :: item
        procedure, pass :: length
    end type List

contains

    subroutine reserve(self, cap)
        type(List{U}), intent(inout) :: self
        integer, intent(in) :: cap
        type(U), allocatable :: tmp(:)
        integer :: cur_cap
        cur_cap = 0
        if (allocated(self%e)) cur_cap = size(self%e)
        if (cur_cap >= cap) return
        allocate(tmp(max(cap, 4)))
        if (self%n > 0) tmp(1:self%n) = self%e(1:self%n)
        call move_alloc(tmp, self%e)
    end subroutine reserve

    subroutine append(self, x)
        type(List{U}), intent(inout) :: self
        type(U), intent(in) :: x
        integer :: cur_cap
        cur_cap = 0
        if (allocated(self%e)) cur_cap = size(self%e)
        if (self%n == cur_cap) call self%reserve(max(2 * cur_cap, 4))
        self%n = self%n + 1
        self%e(self%n) = x
    end subroutine append

    function item(self, i) result(res)
        type(List{U}), intent(in) :: self
        integer, intent(in) :: i
        type(U) :: res
        res = self%e(i)
    end function item

    function length(self) result(n)
        type(List{U}), intent(in) :: self
        integer :: n
        n = self%n
    end function length

    subroutine swap_alloc{U}(a, b)
        type(U), allocatable, intent(inout) :: a(:), b(:)
        type(U), allocatable :: tmp(:)
        call move_alloc(a, tmp)
        call move_alloc(b, a)
        call move_alloc(tmp, b)
    end subroutine swap_alloc

end module traits_generic_move_alloc_01_m

program traits_generic_move_alloc_01
    use traits_generic_move_alloc_01_m
    implicit none

    type(List{integer}) :: ints
    type(List{real(8)}) :: reals
    type(List{character(len=5)}) :: words
    type(List{Point}) :: pts
    type(List{List{integer}}) :: nested
    type(List{integer}) :: inner
    type(Point) :: p
    integer, allocatable :: a(:), b(:)
    integer :: i

    ! Integer list across multiple growth steps (0 -> 4 -> 8 -> 16)
    do i = 1, 12
        call ints%append(i * 10)
    end do
    if (ints%length() /= 12) error stop 1
    do i = 1, 12
        if (ints%item(i) /= i * 10) error stop 2
    end do

    ! Real(8) list
    do i = 1, 6
        call reals%append(real(i, 8) + 0.5_8)
    end do
    if (reals%length() /= 6) error stop 3
    if (abs(reals%item(6) - 6.5_8) > 1.0e-12_8) error stop 4

    ! Fixed-length character list
    call words%append("one  ")
    call words%append("two  ")
    call words%append("three")
    call words%append("four ")
    call words%append("five ")
    if (words%length() /= 5) error stop 5
    if (words%item(3) /= "three") error stop 6
    if (words%item(5) /= "five ") error stop 7

    ! Derived-type list
    do i = 1, 6
        call pts%append(Point(i, i * 2))
    end do
    if (pts%length() /= 6) error stop 8
    p = pts%item(5)
    if (p%x /= 5 .or. p%y /= 10) error stop 9

    ! Nested generic list
    call nested%append(ints)
    if (nested%length() /= 1) error stop 10
    inner = nested%item(1)
    if (inner%length() /= 12 .or. inner%item(12) /= 120) error stop 11

    ! Standalone generic subroutine with move_alloc
    allocate(a(3), b(2))
    a = [1, 2, 3]
    b = [9, 8]
    call swap_alloc(a, b)
    if (size(a) /= 2 .or. a(1) /= 9 .or. a(2) /= 8) error stop 12
    if (size(b) /= 3 .or. b(1) /= 1 .or. b(3) /= 3) error stop 13
end program traits_generic_move_alloc_01
