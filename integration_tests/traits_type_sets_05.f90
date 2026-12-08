! LFortran traits extension test; GFortran does not accept this syntax.
! Elemental array operands for type-set operators (scalar-array, array-scalar,
! and array-array arithmetic, comparison, and logical operations on the same
! type-set parameter).
program traits_type_sets_05
    implicit none

    abstract interface :: INumeric
        integer(*) | real(*) | complex(*)
    end interface

    abstract interface :: IFlag
        logical(*)
    end interface

    integer :: ix(4), iy(4), ires(4)
    real(8) :: rx(4), ry(4), rres(4)
    complex(8) :: cx(2), cy(2), cres(2)
    logical(1) :: l1(3), l2(3), lres(3)

    ix = [1, 2, 3, 4]
    iy = [10, 20, 30, 40]
    ires = axpy_same(2, ix, iy)
    if (any(ires /= [12, 24, 36, 48])) error stop 1

    rx = [1.0d0, 2.0d0, 3.0d0, 4.0d0]
    ry = [0.5d0, 1.5d0, 2.5d0, 3.5d0]
    rres = axpy_same(2.0d0, rx, ry)
    if (any(abs(rres - [2.5d0, 5.5d0, 8.5d0, 11.5d0]) > 1.0d-12)) error stop 2

    cx = [(1.0d0, 2.0d0), (3.0d0, -1.0d0)]
    cy = [(0.5d0, -0.5d0), (1.0d0, 1.0d0)]
    cres = axpy_same((2.0d0, 0.0d0), cx, cy)
    if (any(abs(cres - [(2.5d0, 3.5d0), (7.0d0, -1.0d0)]) > 1.0d-12)) error stop 3

    l1 = [.true., .false., .true.]
    l2 = [.true., .true., .false.]
    lres = combine_flags(l1, l2)
    if (any(logical(lres) .neqv. [.true., .false., .false.])) error stop 4

    print *, "ok"

contains

    function axpy_same{INumeric :: T}(a, x, y) result(res)
        type(T), intent(in) :: a
        type(T), contiguous, intent(in) :: x(:)
        type(T), intent(in) :: y(size(x))
        type(T) :: res(size(x))
        res = a * x + y
    end function axpy_same

    function combine_flags{IFlag :: T}(a, b) result(res)
        type(T), intent(in) :: a(:), b(size(a))
        type(T) :: res(size(a))
        res = a .and. b
    end function combine_flags

end program traits_type_sets_05
