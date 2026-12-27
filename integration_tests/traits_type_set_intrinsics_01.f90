module traits_type_set_intrinsics_01_mod
    use, intrinsic :: iso_fortran_env, only: int32, int64, real32, real64
    implicit none

    abstract interface :: IReal
        real(real32) | real(real64)
    end interface

    abstract interface :: IInt
        integer(int32) | integer(int64)
    end interface

    abstract interface :: IOrdered
        integer(int32) | integer(int64) | real(real32) | real(real64)
    end interface

    abstract interface :: IComplex
        complex(real32) | complex(real64)
    end interface

    abstract interface :: IResidual
        subroutine residual{IReal :: R}(self, x, y, norm_out, max_out)
            type(itself), intent(in), pass :: self
            type(R), intent(in) :: x(:), y(:)
            type(R), intent(out) :: norm_out, max_out
        end subroutine
    end interface

    type, sealed, implements(IResidual) :: LinearResidual
        real(real64) :: scale
    contains
        procedure, pass :: residual => linear_residual
    end type

contains

    pure function d1mach{IReal :: R}(i) result(res)
        integer, intent(in) :: i
        type(R) :: res
        type(R) :: x, b

        x = 1.0_real64
        b = real(radix(x), kind=kind(x))
        select case (i)
        case (1)
            res = b**(minexponent(x) - 1)
        case (2)
            res = huge(x)
        case (3)
            res = b**(-digits(x))
        case (4)
            res = b**(1 - digits(x))
        case (5)
            res = log10(b)
        case default
            error stop 99
        end select
    end function

    subroutine desolver_step{IReal :: R}(t, tout, relerr, abserr, x, h_out, delsgn_out)
        type(R), intent(in) :: t, tout, relerr, abserr, x
        type(R), intent(out) :: h_out, delsgn_out
        type(R) :: del, absdel, eps, fouru

        fouru = 4.0_real64 * d1mach{R}(4)
        eps = max(relerr, abserr, 0.0_real64)
        del = tout - t
        absdel = abs(del)
        delsgn_out = sign(1.0_real64, del)
        h_out = sign(min(max(abs(tout - x), fouru * abs(x)), 1.0_real64), tout - x)
        if (eps < 0.0_real64 .or. absdel < 0.0_real64) error stop 98
    end subroutine

    subroutine test_unary_real{IReal :: R}(x, ok)
        type(R), intent(in) :: x
        logical, intent(out) :: ok
        type(R) :: a(2), y, tol, zero

        zero = real(0.0_real64, kind=kind(x))
        tol = real(1.0d-5, kind=kind(x))
        ok = .true.

        if (abs(abs(zero - x) - x) > tol) ok = .false.
        if (abs(sqrt(x * x) - x) > tol) ok = .false.
        if (abs(log(exp(x)) - x) > tol) ok = .false.
        if (abs(log10(real(100.0_real64, kind=kind(x))) - real(2.0_real64, kind=kind(x))) > tol) ok = .false.
        if (abs(sin(x)**2 + cos(x)**2 - real(1.0_real64, kind=kind(x))) > tol) ok = .false.
        if (abs(tan(x) - sin(x) / cos(x)) > tol) ok = .false.
        if (abs(sin(asin(x)) - x) > tol) ok = .false.
        if (abs(cos(acos(x)) - x) > tol) ok = .false.
        if (abs(tan(atan(x)) - x) > tol) ok = .false.
        if (abs(cosh(x)**2 - sinh(x)**2 - real(1.0_real64, kind=kind(x))) > tol) ok = .false.
        if (abs(tanh(x) - sinh(x) / cosh(x)) > tol) ok = .false.
        if (abs(sinh(asinh(x)) - x) > tol) ok = .false.
        y = x + real(1.0_real64, kind=kind(x))
        if (abs(cosh(acosh(y)) - y) > tol) ok = .false.
        if (abs(tanh(atanh(x)) - x) > tol) ok = .false.
        if (abs(erf(x) + erfc(x) - real(1.0_real64, kind=kind(x))) > tol) ok = .false.
        if (erfc_scaled(x) <= real(0.0_real64, kind=kind(x))) ok = .false.
        if (abs(gamma(real(4.0_real64, kind=kind(x))) - real(6.0_real64, kind=kind(x))) > tol) ok = .false.
        if (abs(log_gamma(real(4.0_real64, kind=kind(x))) - log(real(6.0_real64, kind=kind(x)))) > tol) ok = .false.
        if (abs(aint(real(2.7_real64, kind=kind(x))) - real(2.0_real64, kind=kind(x))) > tol) ok = .false.
        if (abs(anint(real(2.7_real64, kind=kind(x))) - real(3.0_real64, kind=kind(x))) > tol) ok = .false.
        if (fraction(x) <= real(0.0_real64, kind=kind(x))) ok = .false.
        if (spacing(x) <= real(0.0_real64, kind=kind(x))) ok = .false.
        if (rrspacing(x) <= real(0.0_real64, kind=kind(x))) ok = .false.

        ! Array elemental
        a = [zero - x, x]
        a = abs(a)
        if (abs(a(1) - x) > tol .or. abs(a(2) - x) > tol) ok = .false.
    end subroutine

    subroutine test_binary_real{IReal :: R}(a, b, ok)
        type(R), intent(in) :: a, b
        logical, intent(out) :: ok
        type(R) :: tol, res, zero

        zero = real(0.0_real64, kind=kind(a))
        tol = real(1.0d-5, kind=kind(a))
        ok = .true.

        if (abs(sign(a, zero - b) - (zero - abs(a))) > tol) ok = .false.
        if (abs(sign(2.5_real64, zero - b) - real(-2.5_real64, kind=kind(a))) > tol) ok = .false.
        if (abs(mod(a, b) - real(1.0_real64, kind=kind(a))) > tol) ok = .false.
        if (abs(modulo(zero - a, b) - real(2.0_real64, kind=kind(a))) > tol) ok = .false.
        if (abs(dim(a, b) - real(4.0_real64, kind=kind(a))) > tol) ok = .false.
        if (abs(dim(b, a) - real(0.0_real64, kind=kind(a))) > tol) ok = .false.
        res = atan2(real(1.0_real64, kind=kind(a)), real(1.0_real64, kind=kind(a)))
        if (abs(res - atan(real(1.0_real64, kind=kind(a)))) > tol) ok = .false.
        if (abs(hypot(real(3.0_real64, kind=kind(a)), real(4.0_real64, kind=kind(a))) - &
                real(5.0_real64, kind=kind(a))) > tol) ok = .false.
        if (nearest(a, real(1.0_real64, kind=kind(a))) <= a) ok = .false.
    end subroutine

    subroutine test_to_int_and_inquiries_real{IReal :: R}(x, k_out, rad_out, dig_out, &
            minexp_out, maxexp_out, prec_out, rng_out, ok)
        type(R), intent(in) :: x
        integer, intent(out) :: k_out, rad_out, dig_out, minexp_out, maxexp_out, prec_out, rng_out
        logical, intent(out) :: ok
        type(R) :: arr(2), zero
        integer(int64) :: i8
        integer :: iv(2)

        zero = real(0.0_real64, kind=kind(x))
        ok = .true.
        k_out = kind(x)
        rad_out = radix(x)
        dig_out = digits(x)
        minexp_out = minexponent(x)
        maxexp_out = maxexponent(x)
        prec_out = precision(x)
        rng_out = range(x)

        if (tiny(x) <= real(0.0_real64, kind=kind(x))) ok = .false.
        if (epsilon(x) <= real(0.0_real64, kind=kind(x))) ok = .false.
        if (huge(x) <= real(1.0_real64, kind=kind(x))) ok = .false.

        if (int(x) /= 2) ok = .false.
        i8 = int(x, kind=int64)
        if (i8 /= 2_int64) ok = .false.
        if (nint(x) /= 3) ok = .false.
        if (floor(zero - x) /= -3) ok = .false.
        if (ceiling(x) /= 3) ok = .false.
        if (exponent(real(4.0_real64, kind=kind(x))) /= 3) ok = .false.

        arr = [x, zero - x]
        iv = floor(arr)
        if (iv(1) /= 2 .or. iv(2) /= -3) ok = .false.

        if (abs(real(x) - 2.75_real32) > 1.0e-5_real32) ok = .false.
        if (abs(real(x, kind=real64) - 2.75_real64) > 1.0e-5_real64) ok = .false.
    end subroutine

    subroutine test_int_intrinsics{IInt :: I}(a, b, bs_out, ok)
        type(I), intent(in) :: a, b
        integer, intent(out) :: bs_out
        logical, intent(out) :: ok

        type(I) :: zero
        zero = 0
        ok = .true.
        bs_out = bit_size(a)
        if (abs(zero - a) /= a) ok = .false.
        if (sign(a, zero - b) /= zero - a) ok = .false.
        if (mod(a, b) /= 1) ok = .false.
        if (modulo(zero - a, b) /= 2) ok = .false.
        if (dim(a, b) /= 4) ok = .false.
        if (max(a, 0) /= a) ok = .false.
        if (min(a, 100) /= a) ok = .false.
        if (huge(a) <= a) ok = .false.
        if (radix(a) /= 2) ok = .false.
        if (digits(a) /= bs_out - 1) ok = .false.
        if (range(a) <= 0) ok = .false.
        if (int(a) /= 7) ok = .false.
    end subroutine

    subroutine test_complex_intrinsics{IComplex :: CT}(z, ok)
        type(CT), intent(in) :: z
        logical, intent(out) :: ok
        type(CT) :: c

        ok = .true.
        c = conjg(z)
        if (abs(real(c, kind=real64) - 3.0_real64) > 1.0e-5_real64) ok = .false.
        c = exp(z - z)
        if (abs(real(c, kind=real64) - 1.0_real64) > 1.0e-5_real64) ok = .false.
        if (kind(z) /= 4 .and. kind(z) /= 8) ok = .false.
        if (precision(z) <= 0 .or. range(z) <= 0) ok = .false.
    end subroutine

    subroutine test_array_intrinsics{IReal :: R}(v1, v2, mat, ok)
        type(R), intent(in) :: v1(:), v2(:), mat(:,:)
        logical, intent(out) :: ok
        type(R) :: tol, col_sums(2)
        integer :: s(2), lb(1), ub(1)

        tol = real(1.0d-5, kind=kind(v1(1)))
        ok = .true.

        s = shape(mat)
        if (s(1) /= 2 .or. s(2) /= 2) ok = .false.
        lb = lbound(v1)
        ub = ubound(v1)
        if (lb(1) /= 1 .or. ub(1) /= 3) ok = .false.

        if (abs(sum(v1) - real(6.0_real64, kind=kind(v1(1)))) > tol) ok = .false.
        if (abs(product(v1) - real(6.0_real64, kind=kind(v1(1)))) > tol) ok = .false.
        if (abs(maxval(v1) - real(3.0_real64, kind=kind(v1(1)))) > tol) ok = .false.
        if (abs(minval(v1) - real(1.0_real64, kind=kind(v1(1)))) > tol) ok = .false.
        if (abs(norm2(v2) - real(5.0_real64, kind=kind(v1(1)))) > tol) ok = .false.
        if (abs(dot_product(v1, v2) - real(17.0_real64, kind=kind(v1(1)))) > tol) ok = .false.
        if (abs(dot_product(v1, [1.0_real64, 1.0_real64, 1.0_real64]) - &
                real(6.0_real64, kind=kind(v1(1)))) > tol) ok = .false.

        col_sums = sum(mat, dim=1)
        if (abs(col_sums(1) - real(3.0_real64, kind=kind(v1(1)))) > tol) ok = .false.
        if (abs(col_sums(2) - real(7.0_real64, kind=kind(v1(1)))) > tol) ok = .false.
    end subroutine

    subroutine linear_residual{IReal :: R}(self, x, y, norm_out, max_out)
        type(LinearResidual), intent(in) :: self
        type(R), intent(in) :: x(:), y(:)
        type(R), intent(out) :: norm_out, max_out
        type(R) :: diff(size(x))
        type(R) :: s

        s = self%scale
        diff = abs(s * x - y)
        norm_out = norm2(diff)
        max_out = max(maxval(diff), 0.0_real64)
    end subroutine

end module traits_type_set_intrinsics_01_mod

program traits_type_set_intrinsics_01
    use, intrinsic :: iso_fortran_env, only: int32, int64, real32, real64
    use traits_type_set_intrinsics_01_mod
    implicit none

    real(real32) :: r4_h, r4_sgn, r4_norm, r4_max
    real(real64) :: r8_h, r8_sgn, r8_norm, r8_max
    real(real32) :: v1_4(3), v2_4(3), mat_4(2, 2)
    real(real64) :: v1_8(3), v2_8(3), mat_8(2, 2)
    integer :: k, rad, dig, minexp, maxexp, prec, rng, bs
    logical :: ok
    class(IResidual), allocatable :: res_obj

    ! 1. d1mach for real32 and real64
    if (abs(d1mach{real(real32)}(2) - huge(1.0_real32)) > 1.0e30_real32) error stop 1
    if (abs(d1mach{real(real64)}(2) - huge(1.0_real64)) > 1.0e290_real64) error stop 2
    if (abs(d1mach{real(real32)}(4) - epsilon(1.0_real32)) > 1.0e-12_real32) error stop 3
    if (abs(d1mach{real(real64)}(4) - epsilon(1.0_real64)) > 1.0e-20_real64) error stop 4
    if (abs(d1mach{real(real32)}(5) - log10(2.0_real32)) > 1.0e-6_real32) error stop 5
    if (abs(d1mach{real(real64)}(5) - log10(2.0_real64)) > 1.0e-14_real64) error stop 6

    ! 2. DeSolver-style mixed sign/max/min/abs
    call desolver_step{real(real32)}(0.0_real32, 2.5_real32, 1.0e-4_real32, 1.0e-6_real32, 0.0_real32, r4_h, r4_sgn)
    if (abs(r4_sgn - 1.0_real32) > 1.0e-6_real32) error stop 7
    if (abs(r4_h - 1.0_real32) > 1.0e-6_real32) error stop 8

    call desolver_step{real(real64)}(0.0_real64, -0.5_real64, 1.0e-8_real64, 1.0e-10_real64, 0.0_real64, r8_h, r8_sgn)
    if (abs(r8_sgn - (-1.0_real64)) > 1.0e-12_real64) error stop 9
    if (abs(r8_h - (-0.5_real64)) > 1.0e-12_real64) error stop 10

    ! 3. Unary math (real32 and real64)
    call test_unary_real{real(real32)}(0.5_real32, ok)
    if (.not. ok) error stop 11
    call test_unary_real{real(real64)}(0.5_real64, ok)
    if (.not. ok) error stop 12

    ! 4. Binary elemental (real32 and real64)
    call test_binary_real{real(real32)}(7.0_real32, 3.0_real32, ok)
    if (.not. ok) error stop 13
    call test_binary_real{real(real64)}(7.0_real64, 3.0_real64, ok)
    if (.not. ok) error stop 14

    ! 5. To-Integer, real(), and numeric inquiries (real32 and real64)
    call test_to_int_and_inquiries_real{real(real32)}(2.75_real32, k, rad, dig, minexp, maxexp, prec, rng, ok)
    if (.not. ok .or. k /= 4 .or. rad /= 2 .or. dig /= 24 .or. minexp /= -125 .or. maxexp /= 128 .or. prec /= 6 .or. rng /= 37) error stop 15
    call test_to_int_and_inquiries_real{real(real64)}(2.75_real64, k, rad, dig, minexp, maxexp, prec, rng, ok)
    if (.not. ok .or. k /= 8 .or. rad /= 2 .or. dig /= 53 .or. minexp /= -1021 .or. maxexp /= 1024 .or. prec /= 15 .or. rng /= 307) error stop 16

    ! 6. Integer intrinsics (int32 and int64)
    call test_int_intrinsics{integer(int32)}(7_int32, 3_int32, bs, ok)
    if (.not. ok .or. bs /= 32) error stop 17
    call test_int_intrinsics{integer(int64)}(7_int64, 3_int64, bs, ok)
    if (.not. ok .or. bs /= 64) error stop 18

    ! 7. Complex intrinsics (complex32 and complex64)
    call test_complex_intrinsics{complex(real32)}((3.0_real32, 4.0_real32), ok)
    if (.not. ok) error stop 19
    call test_complex_intrinsics{complex(real64)}((3.0_real64, 4.0_real64), ok)
    if (.not. ok) error stop 20

    ! 8. Array inquiry & reductions (real32 and real64)
    v1_4 = [1.0_real32, 2.0_real32, 3.0_real32]
    v2_4 = [0.0_real32, 4.0_real32, 3.0_real32]
    mat_4 = reshape([1.0_real32, 2.0_real32, 3.0_real32, 4.0_real32], [2, 2])
    call test_array_intrinsics{real(real32)}(v1_4, v2_4, mat_4, ok)
    if (.not. ok) error stop 21

    v1_8 = [1.0_real64, 2.0_real64, 3.0_real64]
    v2_8 = [0.0_real64, 4.0_real64, 3.0_real64]
    mat_8 = reshape([1.0_real64, 2.0_real64, 3.0_real64, 4.0_real64], [2, 2])
    call test_array_intrinsics{real(real64)}(v1_8, v2_8, mat_8, ok)
    if (.not. ok) error stop 22

    ! 9. Closed generic trait object method
    res_obj = LinearResidual(2.0_real64)
    call res_obj%residual([1.0_real32, 2.0_real32], [2.0_real32, 1.0_real32], r4_norm, r4_max)
    if (abs(r4_norm - 3.0_real32) > 1.0e-5_real32 .or. abs(r4_max - 3.0_real32) > 1.0e-5_real32) error stop 23
    call res_obj%residual([1.0_real64, 2.0_real64], [2.0_real64, 1.0_real64], r8_norm, r8_max)
    if (abs(r8_norm - 3.0_real64) > 1.0e-12_real64 .or. abs(r8_max - 3.0_real64) > 1.0e-12_real64) error stop 24

    print *, "ok"
end program
