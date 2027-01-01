! LFortran traits extension test; GFortran does not accept this syntax.
! Runtime dispatch for trait objects containing closed type-set generic
! subroutines and functions with trait-object dummy arguments (issue #21256):
! borrowed intent(in) and intent(inout) trait objects, allocatable trait
! objects, assumed-shape trait-object arrays, single-member and multi-member
! type sets, cross-module trait contracts, and dynamic dispatch.
module traits_runtime_generic_06_rhs_m
    implicit none

    abstract interface :: IOdeRhsFunc
        subroutine func(self, x, y, yp)
            pass,    intent(in)  :: self
            real(8), intent(in)  :: x
            real(8), intent(in)  :: y(:)
            real(8), intent(out) :: yp(:)
        end subroutine func
    end interface

    abstract interface :: ICounter
        subroutine bump(self, delta)
            pass,    intent(inout) :: self
            integer, intent(in)    :: delta
        end subroutine bump
        integer function current(self)
            pass, intent(in) :: self
        end function current
    end interface

    type :: LinearRhs
        real(8) :: rate
    end type LinearRhs

    type :: ShiftedRhs
        real(8) :: bias
    end type ShiftedRhs

    type :: Tally
        integer :: total = 0
    end type Tally

    implements IOdeRhsFunc :: LinearRhs
        procedure, pass :: func => linear_rhs_func
    end implements

    implements IOdeRhsFunc :: ShiftedRhs
        procedure, pass :: func => shifted_rhs_func
    end implements

    implements ICounter :: Tally
        procedure, pass :: bump => tally_bump
        procedure, pass :: current => tally_current
    end implements

contains

    subroutine linear_rhs_func(self, x, y, yp)
        class(LinearRhs), intent(in)  :: self
        real(8),         intent(in)  :: x
        real(8),         intent(in)  :: y(:)
        real(8),         intent(out) :: yp(:)
        integer :: i
        do i = 1, size(y)
            yp(i) = self%rate * y(i) + x
        end do
    end subroutine linear_rhs_func

    subroutine shifted_rhs_func(self, x, y, yp)
        class(ShiftedRhs), intent(in)  :: self
        real(8),          intent(in)  :: x
        real(8),          intent(in)  :: y(:)
        real(8),          intent(out) :: yp(:)
        integer :: i
        do i = 1, size(y)
            yp(i) = y(i) + self%bias + 2.0d0 * x
        end do
    end subroutine shifted_rhs_func

    subroutine tally_bump(self, delta)
        class(Tally), intent(inout) :: self
        integer,     intent(in)    :: delta
        self%total = self%total + delta
    end subroutine tally_bump

    integer function tally_current(self)
        class(Tally), intent(in) :: self
        tally_current = self%total
    end function tally_current

end module traits_runtime_generic_06_rhs_m

module traits_runtime_generic_06_orb_m
    use traits_runtime_generic_06_rhs_m
    implicit none

    abstract interface :: IReal
        real(8)
    end interface

    abstract interface :: IRealMulti
        real(4) | real(8)
    end interface

    abstract interface :: INum
        integer | real(8)
    end interface

    abstract interface :: IOrbitIntegrator
        subroutine integrate{IReal::R}(self, rhs)
            pass,               intent(in) :: self
            class(IOdeRhsFunc), intent(in) :: rhs
        end subroutine integrate
    end interface

    abstract interface :: IMultiIntegrator
        subroutine step{IRealMulti::R}(self, rhs, dt, y_in, y1_out, y2_out)
            pass,               intent(in)  :: self
            class(IOdeRhsFunc), intent(in)  :: rhs
            type(R),            intent(in)  :: dt
            real(8),            intent(in)  :: y_in(:)
            real(8),            intent(out) :: y1_out
            real(8),            intent(out) :: y2_out
        end subroutine step
    end interface

    abstract interface :: ICounterOps
        function apply{INum::T}(self, x, counter) result(res)
            pass,            intent(in)    :: self
            type(T),         intent(in)    :: x
            class(ICounter), intent(inout) :: counter
            type(T)                        :: res
        end function apply
        subroutine replace_owner{INum::T}(self, val, owner)
            pass,                         intent(in)    :: self
            type(T),                      intent(in)    :: val
            class(ICounter), allocatable, intent(inout) :: owner
        end subroutine replace_owner
        function sum_counters{INum::T}(self, scale, counters) result(res)
            pass,            intent(in) :: self
            type(T),         intent(in) :: scale
            class(ICounter), intent(in) :: counters(:)
            type(T)                     :: res
        end function sum_counters
    end interface

    type, sealed :: ProblemSetup
        class(IOrbitIntegrator), allocatable :: orb
    end type ProblemSetup

    real(8) :: last_result(2) = 0.0d0

    type :: EulerOrb
        real(8) :: h
    end type EulerOrb

    type :: MidpointOrb
        real(8) :: h
    end type MidpointOrb

    type :: BasicOps
        integer :: step_inc
    end type BasicOps

    implements IOrbitIntegrator :: EulerOrb
        procedure, pass :: integrate => euler_integrate
    end implements

    implements IMultiIntegrator :: EulerOrb
        procedure, pass :: step => euler_step
    end implements

    implements IMultiIntegrator :: MidpointOrb
        procedure, pass :: step => midpoint_step
    end implements

    implements ICounterOps :: BasicOps
        procedure, pass :: apply => basic_apply
        procedure, pass :: replace_owner => basic_replace_owner
        procedure, pass :: sum_counters => basic_sum_counters
    end implements

contains

    subroutine euler_integrate{IReal::R}(self, rhs)
        class(EulerOrb),     intent(in) :: self
        class(IOdeRhsFunc), intent(in) :: rhs
        real(8) :: y(2), yp(2), x8
        type(R) :: x0
        x0 = 1.0d0
        x8 = x0
        y = [2.0d0, 4.0d0]
        call rhs%func(x8, y, yp)
        last_result = y + self%h * yp
    end subroutine euler_integrate

    subroutine euler_step{IRealMulti::R}(self, rhs, dt, y_in, y1_out, y2_out)
        class(EulerOrb),     intent(in)  :: self
        class(IOdeRhsFunc), intent(in)  :: rhs
        type(R),            intent(in)  :: dt
        real(8),            intent(in)  :: y_in(:)
        real(8),            intent(out) :: y1_out
        real(8),            intent(out) :: y2_out
        real(8) :: yp(size(y_in)), y(size(y_in)), dt8
        dt8 = dt
        call rhs%func(0.5d0, y_in, yp)
        y = y_in + (self%h + dt8) * yp
        y1_out = y(1)
        y2_out = y(2)
    end subroutine euler_step

    subroutine midpoint_step{IRealMulti::R}(self, rhs, dt, y_in, y1_out, y2_out)
        class(MidpointOrb),  intent(in)  :: self
        class(IOdeRhsFunc), intent(in)  :: rhs
        type(R),            intent(in)  :: dt
        real(8),            intent(in)  :: y_in(:)
        real(8),            intent(out) :: y1_out
        real(8),            intent(out) :: y2_out
        real(8) :: yp(size(y_in)), ymid(size(y_in)), y(size(y_in)), dt8
        dt8 = dt
        dt8 = self%h + dt8
        call rhs%func(0.5d0, y_in, yp)
        ymid = y_in + 0.5d0 * dt8 * yp
        call rhs%func(0.5d0 + 0.5d0 * dt8, ymid, yp)
        y = y_in + dt8 * yp
        y1_out = y(1)
        y2_out = y(2)
    end subroutine midpoint_step

    function basic_apply{INum::T}(self, x, counter) result(res)
        class(BasicOps),  intent(in)    :: self
        type(T),         intent(in)    :: x
        class(ICounter), intent(inout) :: counter
        type(T)                        :: res
        call counter%bump(self%step_inc)
        res = x + counter%current()
    end function basic_apply

    subroutine basic_replace_owner{INum::T}(self, val, owner)
        class(BasicOps),               intent(in)    :: self
        type(T),                      intent(in)    :: val
        class(ICounter), allocatable, intent(inout) :: owner
        integer :: delta
        delta = self%step_inc
        if (val > 0) delta = delta + 3
        if (allocated(owner)) then
            call owner%bump(delta)
        else
            owner = Tally(delta)
        end if
    end subroutine basic_replace_owner

    function basic_sum_counters{INum::T}(self, scale, counters) result(res)
        class(BasicOps),  intent(in) :: self
        type(T),         intent(in) :: scale
        class(ICounter), intent(in) :: counters(:)
        type(T)                     :: res
        integer :: i, acc
        acc = self%step_inc
        do i = 1, size(counters)
            acc = acc + counters(i)%current()
        end do
        res = scale * acc
    end function basic_sum_counters

end module traits_runtime_generic_06_orb_m

program traits_runtime_generic_06
    use traits_runtime_generic_06_rhs_m
    use traits_runtime_generic_06_orb_m
    implicit none

    type(ProblemSetup) :: setup
    class(IOdeRhsFunc), allocatable :: rhs_obj
    class(IMultiIntegrator), allocatable :: multi
    class(ICounterOps), allocatable :: ops
    class(ICounter), allocatable :: cnt_owner
    class(ICounter), allocatable :: cnt_arr(:)
    type(LinearRhs) :: lin
    type(Tally) :: cnt
    real(8) :: y(2), y1, y2, rres
    integer :: ires

    ! 1. Exact issue #21256 pattern: ProblemSetup with allocatable IOrbitIntegrator
    !    calling generic integrate{real(8)}(rhs) with both concrete and trait-object actuals.
    setup%orb = EulerOrb(0.5d0)
    lin = LinearRhs(3.0d0)
    call setup%orb%integrate{real(8)}(lin)
    ! yp = [3*2+1, 3*4+1] = [7, 13]; last_result = [2, 4] + 0.5*[7, 13] = [5.5, 10.5]
    if (abs(last_result(1) - 5.5d0) > 1.0d-12) error stop 1
    if (abs(last_result(2) - 10.5d0) > 1.0d-12) error stop 2

    rhs_obj = ShiftedRhs(1.0d0)
    call setup%orb%integrate{real(8)}(rhs_obj)
    ! yp = [2+1+2, 4+1+2] = [5, 7]; last_result = [2, 4] + 0.5*[5, 7] = [4.5, 7.5]
    if (abs(last_result(1) - 4.5d0) > 1.0d-12) error stop 3
    if (abs(last_result(2) - 7.5d0) > 1.0d-12) error stop 4

    ! 2. Multi-member type set {real(4) | real(8)} with dynamic dispatch across implementations
    multi = EulerOrb(0.25d0)
    y = [1.0d0, 2.0d0]
    call multi%step{real(4)}(lin, 0.25, y, y1, y2)
    ! dt_eff = 0.5; yp = [3*1+0.5, 3*2+0.5] = [3.5, 6.5]; y = [2.75, 5.25]
    if (abs(y1 - 2.75d0) > 1.0d-12) error stop 5
    if (abs(y2 - 5.25d0) > 1.0d-12) error stop 6

    multi = MidpointOrb(0.0d0)
    y = [2.0d0, 4.0d0]
    call multi%step(rhs_obj, 1.0d0, y, y1, y2)
    ! dt8 = 1.0; yp0 = [2+1+1, 4+1+1] = [4, 6]; ymid = [4, 7]
    ! yp1 = [4+1+2, 7+1+2] = [7, 10]; y = [2+7, 4+10] = [9, 14]
    if (abs(y1 - 9.0d0) > 1.0d-12) error stop 7
    if (abs(y2 - 14.0d0) > 1.0d-12) error stop 8

    ! 3. Generic function with borrowed intent(inout) trait object argument
    ops = BasicOps(5)
    cnt = Tally(10)
    ires = ops%apply(2, cnt)
    if (cnt%total /= 15) error stop 9
    if (ires /= 17) error stop 10

    rres = ops%apply{real(8)}(1.5d0, cnt)
    if (cnt%total /= 20) error stop 11
    if (abs(rres - 21.5d0) > 1.0d-12) error stop 12

    ! 4. Generic subroutine with allocatable trait object argument
    call ops%replace_owner(3, cnt_owner)
    if (.not. allocated(cnt_owner)) error stop 13
    if (cnt_owner%current() /= 8) error stop 14
    call ops%replace_owner{real(8)}(-1.0d0, cnt_owner)
    if (cnt_owner%current() /= 13) error stop 15

    ! 5. Generic function with borrowed assumed-shape trait-object array argument
    allocate(cnt_arr(2))
    cnt_arr(1) = Tally(3)
    cnt_arr(2) = Tally(7)
    ires = ops%sum_counters(2, cnt_arr)
    ! acc = 5 + 3 + 7 = 15; res = 2 * 15 = 30
    if (ires /= 30) error stop 16
    rres = ops%sum_counters{real(8)}(0.5d0, cnt_arr)
    if (abs(rres - 7.5d0) > 1.0d-12) error stop 17

    print *, "ok"
end program traits_runtime_generic_06
