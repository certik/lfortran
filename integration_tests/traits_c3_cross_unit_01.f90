! C3 (TD-25): One identity of a generic type instance across program units.
! Verifies cross-unit identity for List{integer},
! Dictionary{class(character(len=:)), integer}, user generic Box{Point},
! and distinct conformances for Holder{Item}.
module traits_c3_cross_unit_01_types
    implicit none

    type, sealed :: Point
        integer :: x = 0
        integer :: y = 0
    end type Point

    type, sealed :: Box{T}
        type(T) :: val
    contains
        procedure, pass :: get => box_get
        procedure, pass :: set => box_set
    end type Box

    abstract interface :: IScore
        integer function score(self)
            pass, intent(in) :: self
        end function score
    end interface IScore

    type, sealed :: Item
        integer :: v = 0
    end type Item

    type, sealed :: Holder{IScore :: U}
        type(U) :: item
    contains
        procedure, pass :: get_score => holder_score
    end type Holder
contains
    function box_get(self) result(r)
        type(Box{T}), intent(in) :: self
        type(T) :: r
        r = self%val
    end function box_get

    subroutine box_set(self, v)
        type(Box{T}), intent(inout) :: self
        type(T), intent(in) :: v
        self%val = v
    end subroutine box_set

    integer function holder_score(self) result(r)
        type(Holder{U}), intent(in) :: self
        r = self%item%score()
    end function holder_score
end module traits_c3_cross_unit_01_types

module traits_c3_cross_unit_01_impl_a
    use traits_c3_cross_unit_01_types, only: IScore, Item
    implicit none
    implements IScore :: Item
        procedure :: score => score_a
    end implements Item
contains
    integer function score_a(self) result(r)
        type(Item), intent(in) :: self
        r = self%v + 1
    end function score_a
end module traits_c3_cross_unit_01_impl_a

module traits_c3_cross_unit_01_impl_b
    use traits_c3_cross_unit_01_types, only: IScore, Item
    implicit none
    implements IScore :: Item
        procedure :: score => score_b
    end implements Item
contains
    integer function score_b(self) result(r)
        type(Item), intent(in) :: self
        r = self%v * 10
    end function score_b
end module traits_c3_cross_unit_01_impl_b

module traits_c3_cross_unit_01_mod
    use containers, only: List, Dictionary
    use traits_c3_cross_unit_01_types, only: Point, Box, Holder, Item
    use traits_c3_cross_unit_01_impl_a
    implicit none
contains
    function make_int_list() result(xs)
        List{integer} :: xs
        call xs%append(10)
        call xs%append(20)
    end function make_int_list

    subroutine push_int(xs, v)
        List{integer}, intent(inout) :: xs
        integer, intent(in) :: v
        call xs%append(v)
    end subroutine push_int

    function make_str_dict() result(d)
        Dictionary{class(character(len=:)), integer} :: d
        call d%set("one", 1)
        call d%set("two", 2)
    end function make_str_dict

    subroutine add_str_entry(d, k, v)
        Dictionary{class(character(len=:)), integer}, intent(inout) :: d
        character(len=*), intent(in) :: k
        integer, intent(in) :: v
        call d%set(k, v)
    end subroutine add_str_entry

    function make_point_box(x, y) result(b)
        integer, intent(in) :: x, y
        type(Box{Point}) :: b
        call b%set(Point(x, y))
    end function make_point_box

    subroutine shift_point_box(b, dx, dy)
        type(Box{Point}), intent(inout) :: b
        integer, intent(in) :: dx, dy
        type(Point) :: p
        p = b%get()
        call b%set(Point(p%x + dx, p%y + dy))
    end subroutine shift_point_box

    function make_holder_a(v) result(h)
        integer, intent(in) :: v
        type(Holder{Item}) :: h
        h%item = Item(v)
    end function make_holder_a

    function make_poly_point_box(x, y) result(u)
        integer, intent(in) :: x, y
        class(*), allocatable :: u
        type(Box{Point}) :: b
        call b%set(Point(x, y))
        allocate(u, source=b)
    end function make_poly_point_box
end module traits_c3_cross_unit_01_mod

module traits_c3_cross_unit_01_mod_b
    use traits_c3_cross_unit_01_types, only: Holder, Item
    use traits_c3_cross_unit_01_impl_b
    implicit none
contains
    function make_holder_b(v) result(h)
        integer, intent(in) :: v
        type(Holder{Item}) :: h
        h%item = Item(v)
    end function make_holder_b
end module traits_c3_cross_unit_01_mod_b

program traits_c3_cross_unit_01
    use containers, only: List, Dictionary
    use traits_c3_cross_unit_01_types, only: Point, Box, Holder, Item
    use traits_c3_cross_unit_01_mod, only: make_int_list, push_int, &
        make_str_dict, add_str_entry, make_point_box, shift_point_box, &
        make_holder_a, make_poly_point_box
    use traits_c3_cross_unit_01_mod_b, only: make_holder_b
    implicit none

    List{integer} :: xs
    Dictionary{class(character(len=:)), integer} :: d
    type(Box{Point}) :: b
    type(Point) :: p
    class(*), allocatable :: poly_b

    xs = make_int_list()
    call push_int(xs, 30)
    call xs%append(40)
    if (xs%size() /= 4) error stop 1
    if (xs%item(1) /= 10) error stop 2
    if (xs%item(2) /= 20) error stop 3
    if (xs%item(3) /= 30) error stop 4
    if (xs%item(4) /= 40) error stop 5

    d = make_str_dict()
    call add_str_entry(d, "three", 3)
    call d%set("four", 4)
    if (d%size() /= 4) error stop 6
    if (d%get("one") /= 1) error stop 7
    if (d%get("two") /= 2) error stop 8
    if (d%get("three") /= 3) error stop 9
    if (d%get("four") /= 4) error stop 10

    b = make_point_box(3, 4)
    call shift_point_box(b, 5, -1)
    p = b%get()
    if (p%x /= 8 .or. p%y /= 3) error stop 11

    ha := make_holder_a(5)
    hb := make_holder_b(5)
    if (ha%get_score() /= 6) error stop 12
    if (hb%get_score() /= 50) error stop 13

    ! Runtime type identity across units in a single file (_Type_Info_ dedup)
    poly_b = make_poly_point_box(7, 9)
    if (.not. same_type_as(poly_b, b)) error stop 16

    print *, "PASS"
end program traits_c3_cross_unit_01
