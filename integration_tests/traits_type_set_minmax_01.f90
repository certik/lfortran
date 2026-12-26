! LFortran traits extension test; GFortran does not accept this syntax.
! Intrinsic max and min on ordered numeric type-set parameters:
! 2 and 3+ arguments, scalar and elemental array operands (array-array,
! array-scalar, scalar-array, and expression arguments), across real(4),
! real(8), integer(4), and integer(8), plus closed generic trait object
! runtime dispatch.
module traits_type_set_minmax_01_m
    implicit none

    abstract interface :: IReal
        real(4) | real(8)
    end interface

    abstract interface :: IOrdered
        integer(4) | integer(8) | real(4) | real(8)
    end interface

    abstract interface :: IClamp
        function clamp{IOrdered :: T}(self, x, lo, hi) result(r)
            type(itself), intent(in), pass :: self
            type(T), intent(in) :: x, lo, hi
            type(T) :: r
        end function clamp
    end interface

    type, sealed, implements(IClamp) :: RangeClamp
    contains
        procedure, pass :: clamp => clamp_scalar
    end type RangeClamp

contains

    subroutine integrate{IReal :: R}(relerr, abserr, eps)
        type(R), intent(inout) :: relerr, abserr
        type(R), intent(out) :: eps
        eps = max(relerr, abserr)
    end subroutine integrate

    function max2{IOrdered :: T}(a, b) result(r)
        type(T), intent(in) :: a, b
        type(T) :: r
        r = max(a, b)
    end function max2

    function min2{IOrdered :: T}(a, b) result(r)
        type(T), intent(in) :: a, b
        type(T) :: r
        r = min(a, b)
    end function min2

    function max4{IOrdered :: T}(a, b, c, d) result(r)
        type(T), intent(in) :: a, b, c, d
        type(T) :: r
        r = max(a, b, c, d)
    end function max4

    function min3{IOrdered :: T}(a, b, c) result(r)
        type(T), intent(in) :: a, b, c
        type(T) :: r
        r = min(a, b, c)
    end function min3

    function max_expr{IOrdered :: T}(a, b, c) result(r)
        type(T), intent(in) :: a, b, c
        type(T) :: r
        r = max(a + b, c)
    end function max_expr

    function max_arr_arr{IOrdered :: T}(a, b) result(r)
        type(T), intent(in) :: a(:), b(size(a))
        type(T) :: r(size(a))
        r = max(a, b)
    end function max_arr_arr

    function min_arr_arr3{IOrdered :: T}(a, b, c) result(r)
        type(T), intent(in) :: a(:), b(size(a)), c(size(a))
        type(T) :: r(size(a))
        r = min(a, b, c)
    end function min_arr_arr3

    function max_arr_scalar{IOrdered :: T}(a, s) result(r)
        type(T), intent(in) :: a(:)
        type(T), intent(in) :: s
        type(T) :: r(size(a))
        r = max(a, s)
    end function max_arr_scalar

    function min_scalar_arr{IOrdered :: T}(s, a) result(r)
        type(T), intent(in) :: s
        type(T), intent(in) :: a(:)
        type(T) :: r(size(a))
        r = min(s, a)
    end function min_scalar_arr

    function clamp_scalar{IOrdered :: T}(self, x, lo, hi) result(r)
        type(RangeClamp), intent(in) :: self
        type(T), intent(in) :: x, lo, hi
        type(T) :: r
        r = min(max(x, lo), hi)
    end function clamp_scalar

    subroutine check_clamp_obj(obj)
        class(IClamp), intent(in) :: obj
        if (obj%clamp(15, 0, 10) /= 10) error stop 30
        if (obj%clamp(-5_8, 0_8, 10_8) /= 0_8) error stop 31
        if (abs(obj%clamp(0.5_4, 0.0_4, 1.0_4) - 0.5_4) > 1.0e-6_4) error stop 32
        if (abs(obj%clamp(2.5_8, -1.0_8, 1.5_8) - 1.5_8) > 1.0e-12_8) error stop 33
    end subroutine check_clamp_obj

end module traits_type_set_minmax_01_m

program traits_type_set_minmax_01
    use traits_type_set_minmax_01_m
    implicit none

    real(4) :: r4_a, r4_b, r4_eps
    real(8) :: r8_a, r8_b, r8_eps
    integer(4) :: i4_a(4), i4_b(4), i4_c(4), i4_r(4)
    integer(8) :: i8_a(3), i8_b(3), i8_c(3), i8_r(3)
    real(4) :: r4_arr1(3), r4_arr2(3), r4_arr3(3), r4_res(3)
    real(8) :: r8_arr1(3), r8_arr2(3), r8_arr3(3), r8_res(3)
    type(RangeClamp) :: clamper

    ! Exact issue #22135 pattern
    r4_a = 1.0e-4_4
    r4_b = 2.5e-4_4
    call integrate(r4_a, r4_b, r4_eps)
    if (abs(r4_eps - 2.5e-4_4) > 1.0e-9_4) error stop 1

    r8_a = 3.0e-8_8
    r8_b = 1.5e-8_8
    call integrate(r8_a, r8_b, r8_eps)
    if (abs(r8_eps - 3.0e-8_8) > 1.0e-15_8) error stop 2

    ! 2-arg scalar max/min across all 4 types
    if (max2(3, 7) /= 7) error stop 3
    if (min2(3, 7) /= 3) error stop 4
    if (max2(-5_8, 10000000000_8) /= 10000000000_8) error stop 5
    if (min2(-5_8, 10000000000_8) /= -5_8) error stop 6
    if (abs(max2(1.25_4, -2.5_4) - 1.25_4) > 1.0e-6_4) error stop 7
    if (abs(min2(1.25_4, -2.5_4) - (-2.5_4)) > 1.0e-6_4) error stop 8
    if (abs(max2(1.25_8, 2.5_8) - 2.5_8) > 1.0e-12_8) error stop 9
    if (abs(min2(1.25_8, 2.5_8) - 1.25_8) > 1.0e-12_8) error stop 10

    ! 3+ arg scalar max/min across all 4 types
    if (max4(1, 9, 4, 2) /= 9) error stop 11
    if (min3(10, -3, 5) /= -3) error stop 12
    if (max4(1_8, 2_8, 5000000000_8, 3_8) /= 5000000000_8) error stop 13
    if (min3(10_8, 5_8, -9000000000_8) /= -9000000000_8) error stop 14
    if (abs(max4(1.0_4, 4.5_4, 2.0_4, 3.0_4) - 4.5_4) > 1.0e-6_4) error stop 15
    if (abs(min3(1.0_4, -4.5_4, 2.0_4) - (-4.5_4)) > 1.0e-6_4) error stop 16
    if (abs(max4(1.0_8, 4.5_8, 9.25_8, 3.0_8) - 9.25_8) > 1.0e-12_8) error stop 17
    if (abs(min3(1.0_8, 4.5_8, -0.25_8) - (-0.25_8)) > 1.0e-12_8) error stop 18

    ! Expression argument (FunctionCall witness arg)
    if (max_expr(2, 5, 6) /= 7) error stop 19
    if (abs(max_expr(1.5_8, 2.5_8, 3.0_8) - 4.0_8) > 1.0e-12_8) error stop 20

    ! Elemental array max/min: integer(4)
    i4_a = [1, 8, 3, 4]
    i4_b = [5, 2, 7, 4]
    i4_c = [2, 6, 1, 9]
    i4_r = max_arr_arr(i4_a, i4_b)
    if (any(i4_r /= [5, 8, 7, 4])) error stop 21
    i4_r = min_arr_arr3(i4_a, i4_b, i4_c)
    if (any(i4_r /= [1, 2, 1, 4])) error stop 22
    i4_r = max_arr_scalar(i4_a, 4)
    if (any(i4_r /= [4, 8, 4, 4])) error stop 23
    i4_r = min_scalar_arr(5, i4_b)
    if (any(i4_r /= [5, 2, 5, 4])) error stop 24

    ! Elemental array max/min: integer(8)
    i8_a = [10_8, 2_8, 30_8]
    i8_b = [5_8, 20_8, 15_8]
    i8_c = [8_8, 12_8, 3_8]
    i8_r = max_arr_arr(i8_a, i8_b)
    if (any(i8_r /= [10_8, 20_8, 30_8])) error stop 25
    i8_r = min_arr_arr3(i8_a, i8_b, i8_c)
    if (any(i8_r /= [5_8, 2_8, 3_8])) error stop 26

    ! Elemental array max/min: real(4)
    r4_arr1 = [1.0_4, 5.0_4, 2.0_4]
    r4_arr2 = [3.0_4, 2.0_4, 4.0_4]
    r4_arr3 = [0.5_4, 6.0_4, 1.5_4]
    r4_res = max_arr_arr(r4_arr1, r4_arr2)
    if (any(abs(r4_res - [3.0_4, 5.0_4, 4.0_4]) > 1.0e-6_4)) error stop 27
    r4_res = min_arr_arr3(r4_arr1, r4_arr2, r4_arr3)
    if (any(abs(r4_res - [0.5_4, 2.0_4, 1.5_4]) > 1.0e-6_4)) error stop 28

    ! Elemental array max/min: real(8)
    r8_arr1 = [1.0_8, 5.0_8, 2.0_8]
    r8_arr2 = [3.0_8, 2.0_8, 4.0_8]
    r8_arr3 = [0.5_8, 6.0_8, 1.5_8]
    r8_res = max_arr_scalar(r8_arr1, 2.5_8)
    if (any(abs(r8_res - [2.5_8, 5.0_8, 2.5_8]) > 1.0e-12_8)) error stop 29
    r8_res = min_scalar_arr(2.5_8, r8_arr2)
    if (any(abs(r8_res - [2.5_8, 2.0_8, 2.5_8]) > 1.0e-12_8)) error stop 34
    r8_res = min_arr_arr3(r8_arr1, r8_arr2, r8_arr3)
    if (any(abs(r8_res - [0.5_8, 2.0_8, 1.5_8]) > 1.0e-12_8)) error stop 35

    ! Closed generic trait object runtime dispatch
    call check_clamp_obj(clamper)

    print *, "ok"
end program traits_type_set_minmax_01
