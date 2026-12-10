! C7: optional `type` keyword in type declaration statements and data
! component definition statements, including derived types, generic type
! instances `{...}`, type parameters in generic code, attributes, and
! keyword-reading precedence.
module traits_optional_type_01_m
    use, intrinsic :: iso_fortran_env, only: real64
    implicit none
    private
    public :: Point, Segment, Pair, Box, List, Set, pointer, target
    public :: make_point, add_points, swap_any, make_list
    public :: test_keyword_precedence, use_keyword_types

    type :: Point
        real(real64) :: x = 0.0_real64
        real(real64) :: y = 0.0_real64
    end type Point

    ! Derived types whose names are Fortran keywords.
    type :: pointer
        integer :: id = 0
    end type pointer

    type :: target
        integer :: id = 0
    end type target

    type :: Segment
        Point :: start_pt
        Point :: end_pt
    end type Segment

    type :: Pair{A, B}
        A :: first
        B :: second
    end type Pair

    type, sealed :: Box{U}
        U :: val
    contains
        procedure :: get => box_get
    end type Box

    ! Generic types whose names match LFortran's KW_LIST / KW_SET tokens.
    type, sealed :: List{U}
        U, allocatable :: elems(:)
        integer :: n = 0
    contains
        procedure :: append => list_append
        procedure :: item => list_item
    end type List

    type :: Set{U}
        U :: single
    end type Set

    interface
        pure function point_norm_iface(p) result(r)
            import :: Point, real64
            Point, intent(in) :: p
            real(real64) :: r
        end function point_norm_iface
    end interface

contains

    function make_point(x, y) result(p)
        real(real64), intent(in) :: x, y
        Point :: p
        p%x = x
        p%y = y
    end function make_point

    function add_points(a, b) result(res)
        Point, intent(in) :: a, b
        Point :: res
        res%x = a%x + b%x
        res%y = a%y + b%y
    end function add_points

    subroutine swap_any{U}(x, y)
        U, intent(inout) :: x, y
        U :: tmp
        type(U) :: check_synonym
        tmp = x
        check_synonym = y
        x = check_synonym
        y = tmp
    end subroutine swap_any

    function box_get(self) result(r)
        Box{U}, intent(in) :: self
        U :: r
        r = self%val
    end function box_get

    function make_list{U}(xs) result(self)
        U, intent(in) :: xs(:)
        List{U} :: self
        allocate(self%elems(size(xs)))
        self%elems = xs
        self%n = size(xs)
    end function make_list

    subroutine list_append(self, x)
        List{U}, intent(inout) :: self
        U, intent(in) :: x
        U, allocatable :: tmp(:)
        allocate(tmp(self%n + 1))
        if (self%n > 0) tmp(1:self%n) = self%elems(1:self%n)
        tmp(self%n + 1) = x
        call move_alloc(tmp, self%elems)
        self%n = self%n + 1
    end subroutine list_append

    function list_item(self, i) result(x)
        List{U}, intent(in) :: self
        integer, intent(in) :: i
        U :: x
        x = self%elems(i)
    end function list_item

    ! Verify keyword-reading precedence: `intent(in) :: x`, `target :: tgt`,
    ! `dimension :: arr(1:3)`, `allocatable :: dyn`, and `save :: s` keep their
    ! standard Fortran attribute-statement meanings even when derived types
    ! named `pointer` and `target` are in scope.
    subroutine test_keyword_precedence(x, out_sum)
        integer :: x
        intent(in) :: x
        integer, intent(out) :: out_sum
        integer :: tgt
        target :: tgt
        integer, pointer :: ptr
        integer :: arr
        dimension :: arr(1:3)
        integer, dimension(:) :: dyn
        allocatable :: dyn
        integer :: s = 0
        save :: s

        tgt = x
        ptr => tgt
        arr = [1, 2, 3]
        allocate(dyn(2))
        dyn = [10, 20]
        s = s + 1
        out_sum = ptr + sum(arr) + sum(dyn) + s
    end subroutine test_keyword_precedence

    ! Derived types named after keywords still work via `type(keyword) :: ...`.
    function use_keyword_types(k) result(s)
        integer, intent(in) :: k
        type(pointer) :: p
        type(target) :: t
        integer :: s
        p%id = k
        t%id = k + 1
        s = p%id + t%id
    end function use_keyword_types

end module traits_optional_type_01_m

program traits_optional_type_01
    use, intrinsic :: iso_fortran_env, only: real64
    use traits_optional_type_01_m
    implicit none

    Point :: p1, p2, p3
    Point, allocatable :: pts(:)
    Point, dimension(2) :: fixed_pts
    Segment :: seg
    Pair{integer, real(real64)} :: pr
    Pair{Point, integer} :: pt_pair
    Box{Point} :: b_pt
    Box{Pair{integer, real(real64)}} :: nested
    List{real(real64)} :: rlist
    List{Point} :: plist
    Set{integer} :: iset
    type(pointer) :: ptype_val
    integer :: kw_sum, kw_types_sum
10  Point :: labeled_pt

    p1 = make_point(1.0_real64, 2.0_real64)
    p2 = make_point(3.0_real64, 4.0_real64)
    p3 = add_points(p1, p2)
    if (abs(p3%x - 4.0_real64) > 1.0e-12_real64) error stop 1
    if (abs(p3%y - 6.0_real64) > 1.0e-12_real64) error stop 2

    allocate(pts(2))
    pts(1) = p1
    pts(2) = p2
    call swap_any(pts(1), pts(2))
    if (abs(pts(1)%x - 3.0_real64) > 1.0e-12_real64) error stop 3
    if (abs(pts(2)%x - 1.0_real64) > 1.0e-12_real64) error stop 4

    fixed_pts(1) = p1
    fixed_pts(2) = p2
    seg = Segment(fixed_pts(1), fixed_pts(2))
    if (abs(seg%end_pt%y - 4.0_real64) > 1.0e-12_real64) error stop 5

    labeled_pt = Point(7.0_real64, 8.0_real64)
    if (abs(labeled_pt%x - 7.0_real64) > 1.0e-12_real64) error stop 6

    pr = Pair{integer, real(real64)}(42, 3.5_real64)
    if (pr%first /= 42) error stop 7
    if (abs(pr%second - 3.5_real64) > 1.0e-12_real64) error stop 8

    pt_pair = Pair{Point, integer}(p1, 9)
    if (pt_pair%second /= 9) error stop 9
    if (abs(pt_pair%first%y - 2.0_real64) > 1.0e-12_real64) error stop 10

    b_pt = Box{Point}(p2)
    p3 = b_pt%get()
    if (abs(p3%x - 3.0_real64) > 1.0e-12_real64) error stop 11
    p3 = box_point_get(b_pt)
    if (abs(p3%y - 4.0_real64) > 1.0e-12_real64) error stop 12

    nested = Box{Pair{integer, real(real64)}}(pr)
    if (nested%val%first /= 42) error stop 13

    rlist = make_list([1.5_real64, 2.5_real64])
    call rlist%append(3.5_real64)
    if (rlist%n /= 3) error stop 14
    if (abs(rlist%item(3) - 3.5_real64) > 1.0e-12_real64) error stop 15

    plist = make_list([p1, p2])
    call plist%append(labeled_pt)
    if (plist%n /= 3) error stop 16
    p3 = plist%item(3)
    if (abs(p3%y - 8.0_real64) > 1.0e-12_real64) error stop 17

    iset = Set{integer}(99)
    if (iset%single /= 99) error stop 18

    block
        Point :: blk_p
        blk_p = make_point(5.0_real64, 6.0_real64)
        if (abs(blk_p%x - 5.0_real64) > 1.0e-12_real64) error stop 19
    end block

    call test_keyword_precedence(5, kw_sum)
    ! 5 + (1+2+3) + (10+20) + 1 = 42
    if (kw_sum /= 42) error stop 20

    ptype_val = pointer(123)
    if (ptype_val%id /= 123) error stop 21

    kw_types_sum = use_keyword_types(10)
    if (kw_types_sum /= 21) error stop 22

    print *, "ok"
contains

    function box_point_get(b) result(r)
        Box{Point}, intent(in) :: b
        Point :: r
        r = b%val
    end function box_point_get

end program traits_optional_type_01
