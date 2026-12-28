! LFortran traits extension test; GFortran does not accept this syntax.
! Deferred dispatch of closed generic trait subroutines from inside generic
! procedures (including with optional allocatable arguments), explicit-shape
! array dummy arguments in closed generic trait methods, and unary +/- on
! type-set parameters.
module traits_deferred_subroutine_01_m
    use, intrinsic :: iso_fortran_env, only: real32, real64
    implicit none
    private
    public :: IReal, IKernel, ISolver, IDriver, NegScaleKernel, ExplicitSolver, &
        SimpleDriver

    abstract interface :: IReal
        real(real32) | real(real64)
    end interface

    abstract interface :: IKernel
        subroutine eval{IReal :: R}(self, x, y)
            pass, intent(in) :: self
            type(R), intent(in) :: x(:)
            type(R), intent(out) :: y(:)
        end subroutine eval
    end interface

    abstract interface :: ISolver
        subroutine solve{IReal :: R}(self, kernel, n, y, yout)
            pass, intent(inout) :: self
            class(IKernel), intent(in) :: kernel
            integer, intent(in) :: n
            type(R), intent(inout) :: y(n)
            type(R), optional, allocatable, intent(out) :: yout(:)
        end subroutine solve
    end interface

    abstract interface :: IDriver
        subroutine run{IReal :: R}(self, kernel, y, yout)
            pass, intent(inout) :: self
            class(IKernel), intent(in) :: kernel
            type(R), intent(inout) :: y(:)
            type(R), optional, allocatable, intent(out) :: yout(:)
        end subroutine run
    end interface

    type, sealed, implements(IKernel) :: NegScaleKernel
        real(real64) :: factor = 2.0_real64
    contains
        procedure :: eval => neg_scale_eval
    end type

    type, sealed, implements(ISolver) :: ExplicitSolver
        integer :: calls = 0
    contains
        procedure :: solve => explicit_solve
    end type

    type, sealed, implements(IDriver) :: SimpleDriver
        class(ISolver), allocatable :: solver
    contains
        initial :: init_driver
        procedure :: run => driver_run
    end type

contains

    function init_driver(solver) result(self)
        class(ISolver), intent(in) :: solver
        type(SimpleDriver) :: self
        self%solver = solver
    end function init_driver

    subroutine neg_scale_eval{IReal :: R}(self, x, y)
        type(NegScaleKernel), intent(in) :: self
        type(R), intent(in) :: x(:)
        type(R), intent(out) :: y(:)
        type(R) :: f
        integer :: i
        f = self%factor
        do i = 1, size(x)
            y(i) = -f * x(i) + (+x(i))
        end do
    end subroutine neg_scale_eval

    subroutine explicit_solve{IReal :: R}(self, kernel, n, y, yout)
        type(ExplicitSolver), intent(inout) :: self
        class(IKernel), intent(in) :: kernel
        integer, intent(in) :: n
        type(R), intent(inout) :: y(n)
        type(R), optional, allocatable, intent(out) :: yout(:)
        type(R) :: tmp(n)
        self%calls = self%calls + 1
        call kernel%eval(y, tmp)
        y = tmp
        if (present(yout)) then
            allocate(yout(n))
            yout = -y
        end if
    end subroutine explicit_solve

    subroutine driver_run{IReal :: R}(self, kernel, y, yout)
        type(SimpleDriver), intent(inout) :: self
        class(IKernel), intent(in) :: kernel
        type(R), intent(inout) :: y(:)
        type(R), optional, allocatable, intent(out) :: yout(:)
        integer :: n
        n = size(y)
        call self%solver%solve(kernel, n, y, yout)
    end subroutine driver_run

end module traits_deferred_subroutine_01_m

program traits_deferred_subroutine_01
    use, intrinsic :: iso_fortran_env, only: real32, real64
    use traits_deferred_subroutine_01_m
    implicit none

    class(IDriver), allocatable :: drv
    class(IKernel), allocatable :: kern
    real(real32) :: y4(3)
    real(real32), allocatable :: out4(:)
    real(real64) :: y8(3)
    real(real64), allocatable :: out8(:)

    kern = NegScaleKernel(3.0_real64)
    drv = SimpleDriver(ExplicitSolver())

    ! real32 with optional allocatable output present
    y4 = [1.0_real32, -2.0_real32, 4.0_real32]
    call drv%run(kern, y4, out4)
    if (any(abs(y4 - [-2.0_real32, 4.0_real32, -8.0_real32]) > 1.0e-5_real32)) error stop 1
    if (.not. allocated(out4)) error stop 2
    if (any(abs(out4 - [2.0_real32, -4.0_real32, 8.0_real32]) > 1.0e-5_real32)) error stop 3

    ! real32 with optional output omitted
    call drv%run(kern, y4)
    if (any(abs(y4 - [4.0_real32, -8.0_real32, 16.0_real32]) > 1.0e-5_real32)) error stop 4

    ! real64 with optional allocatable output present
    y8 = [1.5_real64, -2.5_real64, 3.5_real64]
    call drv%run(kern, y8, out8)
    if (any(abs(y8 - [-3.0_real64, 5.0_real64, -7.0_real64]) > 1.0e-12_real64)) error stop 5
    if (.not. allocated(out8)) error stop 6
    if (any(abs(out8 - [3.0_real64, -5.0_real64, 7.0_real64]) > 1.0e-12_real64)) error stop 7

    ! real64 with optional output omitted
    call drv%run(kern, y8)
    if (any(abs(y8 - [6.0_real64, -10.0_real64, 14.0_real64]) > 1.0e-12_real64)) error stop 8

    print *, "ok"
end program traits_deferred_subroutine_01
