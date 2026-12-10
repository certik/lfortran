module traits_c4_generics_01_m
    use, intrinsic :: iso_fortran_env, only: int8, int16, int32, int64, &
        real32, real64
    use, intrinsic :: generics, only: Hasher, Equatable, Hashable, Comparable
    implicit none
    private
    public :: Point, Tag, OrderedPair, hash_value, hash_not_equal, &
        is_equal, is_not_equal, is_lt, is_le, is_gt, is_ge, &
        count_not_equal, count_ge

    type, sealed :: OrderedPair{Comparable :: T}
        type(T) :: first, second
    contains
        procedure, pass :: is_sorted
        procedure, pass :: differs
    end type OrderedPair

    type, sealed :: Point
        integer :: x, y
    end type Point

    implements Hashable + Comparable :: Point
        procedure, static :: operator(==) => point_eq
        procedure, static :: operator(<)  => point_lt
        procedure         :: hash         => point_hash
    end implements Point

    type, sealed :: Tag
        integer :: id
    end type Tag

    implements Hashable :: Tag
        procedure, static :: operator(==) => tag_eq
        procedure         :: hash         => tag_hash
    end implements Tag

contains

    elemental function point_eq(lhs, rhs) result(res)
        type(Point), intent(in) :: lhs, rhs
        logical                 :: res
        res = (lhs%x == rhs%x .and. lhs%y == rhs%y)
    end function point_eq

    elemental function point_lt(lhs, rhs) result(res)
        type(Point), intent(in) :: lhs, rhs
        logical                 :: res
        if (lhs%x /= rhs%x) then
            res = (lhs%x < rhs%x)
        else
            res = (lhs%y < rhs%y)
        end if
    end function point_lt

    subroutine point_hash(self, state)
        type(Point),  intent(in)    :: self
        type(Hasher), intent(inout) :: state
        call state%combine(self%x)
        call state%combine(self%y)
    end subroutine point_hash

    elemental function tag_eq(lhs, rhs) result(res)
        type(Tag), intent(in) :: lhs, rhs
        logical               :: res
        res = (lhs%id == rhs%id)
    end function tag_eq

    subroutine tag_hash(self, state)
        type(Tag),    intent(in)    :: self
        type(Hasher), intent(inout) :: state
        call state%combine(self%id)
    end subroutine tag_hash

    function is_sorted(self) result(res)
        type(OrderedPair{T}), intent(in) :: self
        logical                          :: res
        res = (self%first <= self%second .and. self%second >= self%first)
    end function is_sorted

    function differs(self) result(res)
        type(OrderedPair{T}), intent(in) :: self
        logical                          :: res
        res = (self%first /= self%second)
    end function differs

    function hash_value{Hashable :: T}(x) result(h)
        type(T), intent(in) :: x
        integer(int64)      :: h
        type(Hasher)        :: state
        call state%combine(x)
        h = state%finalize()
    end function hash_value

    function hash_not_equal{Hashable :: T}(a, b) result(res)
        type(T), intent(in) :: a, b
        logical             :: res
        res = (a /= b)
    end function hash_not_equal

    function is_equal{Equatable :: T}(a, b) result(res)
        type(T), intent(in) :: a, b
        logical             :: res
        res = (a == b)
    end function is_equal

    function is_not_equal{Equatable :: T}(a, b) result(res)
        type(T), intent(in) :: a, b
        logical             :: res
        res = (a /= b)
    end function is_not_equal

    function is_lt{Comparable :: T}(a, b) result(res)
        type(T), intent(in) :: a, b
        logical             :: res
        res = (a < b)
    end function is_lt

    function is_le{Comparable :: T}(a, b) result(res)
        type(T), intent(in) :: a, b
        logical             :: res
        res = (a <= b)
    end function is_le

    function is_gt{Comparable :: T}(a, b) result(res)
        type(T), intent(in) :: a, b
        logical             :: res
        res = (a > b)
    end function is_gt

    function is_ge{Comparable :: T}(a, b) result(res)
        type(T), intent(in) :: a, b
        logical             :: res
        res = (a >= b)
    end function is_ge

    function count_not_equal{Equatable :: T}(a, b) result(n)
        type(T), intent(in) :: a(:), b(:)
        integer             :: n
        n = count(a /= b)
    end function count_not_equal

    function count_ge{Comparable :: T}(a, b) result(n)
        type(T), intent(in) :: a(:), b(:)
        integer             :: n
        n = count(a >= b)
    end function count_ge

end module traits_c4_generics_01_m

program traits_c4_generics_01
    use, intrinsic :: iso_fortran_env, only: int8, int16, int32, int64, &
        real32, real64
    use generics, only: Hasher
    use traits_c4_generics_01_m
    implicit none

    type(Point) :: p1, p2, p3
    type(Tag) :: t1, t2
    type(Hasher) :: h1, h2, h3, h4
    type(OrderedPair{Point}) :: op1, op2
    type(OrderedPair{integer}) :: oi
    character(len=5) :: s5
    character(len=8) :: s8
    character(len=:), allocatable :: sd
    real(real32) :: r32_pos, r32_neg
    real(real64) :: r64_pos, r64_neg
    real(16) :: r128_pos, r128_neg
    complex(real32) :: c32_a, c32_b
    complex(real64) :: c64_a, c64_b

    ! 1. Integer kinds: Equatable, Hashable, Comparable + derived operators
    if (.not. is_equal(10_int8, 10_int8)) error stop 1
    if (.not. is_not_equal(10_int8, 11_int8)) error stop 2
    if (.not. is_lt(1_int16, 2_int16)) error stop 3
    if (.not. is_le(2_int16, 2_int16)) error stop 4
    if (.not. is_gt(5_int32, 3_int32)) error stop 5
    if (.not. is_ge(5_int32, 5_int32)) error stop 6
    if (is_ge(4_int64, 5_int64)) error stop 7
    if (hash_value(42_int8) /= hash_value(42_int8)) error stop 8
    if (hash_value(42_int16) == hash_value(43_int16)) error stop 9
    if (hash_value(42_int32) /= hash_value(42_int32)) error stop 10
    if (hash_value(42_int64) == hash_value(43_int64)) error stop 11

    ! 2. Real kinds: -0.0 and +0.0 hash identically, Comparable derived ops
    r32_pos = 0.0_real32
    r32_neg = -0.0_real32
    if (hash_value(r32_pos) /= hash_value(r32_neg)) error stop 12
    if (.not. is_le(1.5_real32, 1.5_real32)) error stop 13
    if (.not. is_gt(2.5_real32, 1.5_real32)) error stop 14

    r64_pos = 0.0_real64
    r64_neg = -0.0_real64
    if (hash_value(r64_pos) /= hash_value(r64_neg)) error stop 15
    if (hash_value(1.0_real64) == hash_value(2.0_real64)) error stop 16
    if (.not. is_ge(2.0_real64, 1.0_real64)) error stop 17
    if (.not. is_not_equal(1.0_real64, 2.0_real64)) error stop 18

    r128_pos = 0.0_16
    r128_neg = -0.0_16
    if (hash_value(r128_pos) /= hash_value(r128_neg)) error stop 19
    if (.not. is_lt(1.0_16, 2.0_16)) error stop 20
    if (.not. is_ge(2.0_16, 2.0_16)) error stop 21

    ! 3. Logical kinds: Equatable (== bound to .eqv., /= derived), Hashable
    if (.not. is_equal(.true._1, .true._1)) error stop 22
    if (.not. is_not_equal(.true._1, .false._1)) error stop 23
    if (.not. is_equal(.false._2, .false._2)) error stop 24
    if (.not. is_not_equal(.true._4, .false._4)) error stop 25
    if (is_not_equal(.true._8, .true._8)) error stop 26
    if (hash_value(.true._4) == hash_value(.false._4)) error stop 27
    if (hash_value(.true._1) /= hash_value(.true._1)) error stop 28
    if (hash_value(.false._2) /= hash_value(.false._2)) error stop 29
    if (hash_value(.true._8) /= hash_value(.true._8)) error stop 30

    ! 4. Character: trailing blanks ignored by hash, Comparable derived ops
    s5 = "abc  "
    s8 = "abc"
    sd = "abc   "
    if (.not. is_equal(s5, s8)) error stop 31
    if (is_not_equal(s5, s8)) error stop 32
    if (hash_value(s5) /= hash_value(s8)) error stop 33
    call h1%combine(s5)
    call sd%hash(h2)
    if (h1%finalize() /= h2%finalize()) error stop 34
    if (hash_value("abc") == hash_value("abd")) error stop 35
    if (.not. is_lt("apple", "banana")) error stop 36
    if (.not. is_le("apple", "apple ")) error stop 37
    if (.not. is_gt("zebra", "apple")) error stop 38
    if (.not. is_ge("zebra", "zebra")) error stop 39

    ! 5. Complex kinds: Equatable, Hashable, -0.0 normalization
    c32_a = cmplx(-0.0_real32, 0.0_real32, kind=real32)
    c32_b = cmplx(0.0_real32, -0.0_real32, kind=real32)
    if (.not. is_equal(c32_a, c32_b)) error stop 40
    if (hash_value(c32_a) /= hash_value(c32_b)) error stop 41
    c64_a = cmplx(1.0_real64, -2.0_real64, kind=real64)
    c64_b = cmplx(1.0_real64, 2.0_real64, kind=real64)
    if (.not. is_not_equal(c64_a, c64_b)) error stop 42
    if (hash_value(c64_a) == hash_value(c64_b)) error stop 43

    ! 6. User-defined Point (Hashable + Comparable) and Tag (Hashable)
    p1 = Point(1, 2)
    p2 = Point(1, 3)
    p3 = Point(2, 1)
    if (.not. is_equal(p1, Point(1, 2))) error stop 44
    if (.not. is_not_equal(p1, p2)) error stop 45
    if (.not. is_lt(p1, p2)) error stop 46
    if (.not. is_le(p1, p1)) error stop 47
    if (.not. is_gt(p3, p2)) error stop 48
    if (.not. is_ge(p3, p3)) error stop 49
    if (is_gt(p1, p2)) error stop 50
    if (hash_value(p1) /= hash_value(Point(1, 2))) error stop 51
    if (hash_value(p1) == hash_value(Point(2, 1))) error stop 52

    t1 = Tag(7)
    t2 = Tag(8)
    if (.not. is_equal(t1, Tag(7))) error stop 53
    if (.not. is_not_equal(t1, t2)) error stop 54
    if (hash_value(t1) == hash_value(t2)) error stop 55

    ! 7. Direct Hasher combine sequence determinism & Hashable derived /=
    call h3%combine(p1)
    call h3%combine("hello")
    call h4%combine(Point(1, 2))
    call h4%combine("hello   ")
    if (h3%finalize() /= h4%finalize()) error stop 56
    if (.not. hash_not_equal(t1, t2)) error stop 61
    if (hash_not_equal(t1, Tag(7))) error stop 62

    ! 8. Elemental derived operators on arrays in generic code
    if (count_not_equal([1, 2, 3, 4], [1, 9, 3, 8]) /= 2) error stop 57
    if (count_ge([1, 5, 3, 4], [2, 5, 1, 9]) /= 2) error stop 58
    if (count_not_equal([p1, p2], [Point(1, 2), p3]) /= 1) error stop 59
    if (count_ge([p1, p3], [p2, p2]) /= 1) error stop 60

    ! 9. Generic derived type with Comparable derived operators
    op1 = OrderedPair{Point}(p1, p2)
    op2 = OrderedPair{Point}(p3, p1)
    oi = OrderedPair{integer}(5, 5)
    if (.not. op1%is_sorted()) error stop 63
    if (.not. op1%differs()) error stop 64
    if (op2%is_sorted()) error stop 65
    if (.not. oi%is_sorted()) error stop 66
    if (oi%differs()) error stop 67

    print *, "ok"
end program traits_c4_generics_01
