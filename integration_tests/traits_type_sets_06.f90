! LFortran traits extension test; GFortran does not accept this syntax.
! Mixed type-set parameter binary operations, mixed concrete/type-set
! operations, elemental array expressions, and cross-type-set numeric
! assignments, including the axpy example from issue #20003.
program traits_type_sets_06
    implicit none

    abstract interface :: INumeric
        integer(*) | real(*) | complex(*)
    end interface

    real(kind(1.0))  :: a = 2.0
    integer          :: x(4) = 3
    real(kind(1.d0)) :: y(4) = 2.d0
    real(kind(1.d0)) :: r8(4)

    real(4)          :: x4(4)
    complex(8)       :: cy(4), cres(4)
    complex(4)       :: ca
    real(8)          :: rx8(4)
    integer          :: iy(4), ires(4)

    ! Exact issue #20003 case: real(4) * integer(4)(:) + real(8)(:) -> real(8)(:)
    r8 = axpy(a, x, y)
    if (any(abs(r8 - 8.0d0) > 1.0d-12)) error stop 1

    ! integer(4) * real(4)(:) + complex(8)(:) -> complex(8)(:)
    x4 = [1.0, 2.0, 3.0, 4.0]
    cy = [(1.0d0, 1.0d0), (2.0d0, -1.0d0), (0.0d0, 3.0d0), (-1.0d0, 0.5d0)]
    cres = axpy(2, x4, cy)
    if (any(abs(cres - [(3.0d0, 1.0d0), (6.0d0, -1.0d0), &
                        (6.0d0, 3.0d0), (7.0d0, 0.5d0)]) > 1.0d-12)) error stop 2

    ! complex(4) * real(8)(:) has promoted type complex(8) (neither T nor U)
    ca = (1.0, 2.0)
    rx8 = [2.0d0, 3.0d0, 4.0d0, 5.0d0]
    cres = axpy(ca, rx8, cy)
    if (any(abs(cres - [(3.0d0, 5.0d0), (5.0d0, 5.0d0), &
                        (4.0d0, 11.0d0), (4.0d0, 10.5d0)]) > 1.0d-12)) error stop 3

    ! Numeric conversion on assignment into integer(4)
    iy = [1, 2, 3, 4]
    ires = axpy(2.0d0, x4, iy)
    if (any(ires /= [3, 6, 9, 12])) error stop 4

    ! Mixed concrete + type-set expression
    r8 = scale_plus_one(x)
    if (any(abs(r8 - 7.0d0) > 1.0d-12)) error stop 5

    ! Cross-type-set scalar assignment
    if (abs(convert_val(3, 0.0d0) - 3.0d0) > 1.0d-12) error stop 6

    ! Generic-to-generic forwarding of mixed type-set operations
    r8 = forward_axpy(a, x, y)
    if (any(abs(r8 - 8.0d0) > 1.0d-12)) error stop 7

    print *, r8

contains

    function axpy{INumeric::T,INumeric::U,INumeric::V}(a,x,y) result(res)
        type(T),             intent(in) :: a
        type(U), contiguous, intent(in) :: x(:)
        type(V),             intent(in) :: y(size(x))
        type(V)                         :: res(size(x))
        res = a*x + y
    end function axpy

    function scale_plus_one{INumeric::T}(x) result(res)
        type(T), intent(in) :: x(:)
        real(8)             :: res(size(x))
        res = 2 * x + 1.0d0
    end function scale_plus_one

    function convert_val{INumeric::T, INumeric::V}(a, mold) result(res)
        type(T), intent(in) :: a
        type(V), intent(in) :: mold
        type(V)             :: res
        res = a
    end function convert_val

    function forward_axpy{INumeric::P, INumeric::Q, INumeric::R}(a, x, y) result(res)
        type(P),             intent(in) :: a
        type(Q), contiguous, intent(in) :: x(:)
        type(R),             intent(in) :: y(size(x))
        type(R)                         :: res(size(x))
        res = axpy(a, x, y)
    end function forward_axpy

end program traits_type_sets_06
