! LFortran traits extension test; GFortran does not accept this syntax.
! Runtime dispatch for trait objects whose methods are generic subroutines over
! finite type sets (issue #20881): single-member and multi-member type sets,
! nopass and pass receivers, scalar in/inout/out and assumed-shape array
! arguments of type(R), explicit and deduced type arguments, and dynamic
! dispatch across multiple concrete implementations.
module traits_runtime_generic_05_m
    implicit none

    abstract interface :: IReal
        real(8)
    end interface

    abstract interface :: IRealMulti
        real(4) | real(8)
    end interface

    abstract interface :: INumSub
        integer | real(8)
    end interface

    abstract interface :: IOrbitIntegrator
        subroutine integrate{IReal :: R}()
        end subroutine integrate
    end interface

    abstract interface :: IOrbitStepper
        subroutine step{IRealMulti :: R}(self, dt, x)
            type(itself), intent(inout), pass :: self
            type(R), intent(in) :: dt
            type(R), intent(inout) :: x
        end subroutine step
        integer function get_count(self)
            type(itself), intent(in), pass :: self
        end function get_count
    end interface

    abstract interface :: IArrayAccum
        subroutine sum_into{INumSub :: T}(self, arr, total)
            type(itself), intent(in), pass :: self
            type(T), intent(in) :: arr(:)
            type(T), intent(out) :: total
        end subroutine sum_into
    end interface

    type :: ProblemSetup
        class(IOrbitIntegrator), allocatable :: orb
    end type ProblemSetup

    integer :: nopass_calls = 0

    type :: NopassOrb
    end type NopassOrb

    type :: ScaledOrb
        integer :: factor
        integer :: calls = 0
    end type ScaledOrb

    type :: OffsetOrb
        integer :: offset
        integer :: calls = 0
    end type OffsetOrb

    type :: BiasAccum
        integer :: bias
    end type BiasAccum

    implements IOrbitIntegrator :: NopassOrb
        procedure, nopass :: integrate => nopass_integrate
    end implements

    implements IOrbitStepper :: ScaledOrb
        procedure, pass :: step => scaled_step
        procedure, pass :: get_count => scaled_count
    end implements

    implements IOrbitStepper :: OffsetOrb
        procedure, pass :: step => offset_step
        procedure, pass :: get_count => offset_count
    end implements

    implements IArrayAccum :: BiasAccum
        procedure, pass :: sum_into => bias_sum_into
    end implements

contains

    subroutine nopass_integrate{IReal :: R}()
        type(R) :: dummy
        dummy = 1.0d0
        if (dummy > 0.0d0) nopass_calls = nopass_calls + 1
    end subroutine nopass_integrate

    subroutine scaled_step{IRealMulti :: R}(self, dt, x)
        class(ScaledOrb), intent(inout) :: self
        type(R), intent(in) :: dt
        type(R), intent(inout) :: x
        self%calls = self%calls + 1
        x = x + dt * self%factor
    end subroutine scaled_step

    integer function scaled_count(self)
        class(ScaledOrb), intent(in) :: self
        scaled_count = self%calls
    end function scaled_count

    subroutine offset_step{IRealMulti :: R}(self, dt, x)
        class(OffsetOrb), intent(inout) :: self
        type(R), intent(in) :: dt
        type(R), intent(inout) :: x
        self%calls = self%calls + 1
        x = x + dt + self%offset
    end subroutine offset_step

    integer function offset_count(self)
        class(OffsetOrb), intent(in) :: self
        offset_count = self%calls
    end function offset_count

    subroutine bias_sum_into{INumSub :: T}(self, arr, total)
        class(BiasAccum), intent(in) :: self
        type(T), intent(in) :: arr(:)
        type(T), intent(out) :: total
        integer :: i
        total = self%bias
        do i = 1, size(arr)
            total = total + arr(i)
        end do
    end subroutine bias_sum_into

end module traits_runtime_generic_05_m

program traits_runtime_generic_05
    use traits_runtime_generic_05_m
    implicit none

    type(ProblemSetup) :: setup
    class(IOrbitStepper), allocatable :: stepper
    class(IArrayAccum), allocatable :: accum
    real(4) :: x4
    real(8) :: x8, rtotal
    integer :: itotal

    ! Single-member type set with nopass 0-arg generic subroutine (issue #20881)
    setup%orb = NopassOrb()
    call setup%orb%integrate{real(8)}()
    call setup%orb%integrate{real(8)}()
    if (nopass_calls /= 2) error stop 1

    ! Multi-member type set {real(4), real(8)} with pass(inout) and type(R) args
    stepper = ScaledOrb(3, 0)
    x4 = 1.0
    call stepper%step{real(4)}(2.0, x4)
    if (abs(x4 - 7.0) > 1.0e-6) error stop 2
    x8 = 10.0d0
    call stepper%step{real(8)}(0.5d0, x8)
    if (abs(x8 - 11.5d0) > 1.0d-12) error stop 3
    call stepper%step(2.0d0, x8)
    if (abs(x8 - 17.5d0) > 1.0d-12) error stop 4
    if (stepper%get_count() /= 3) error stop 5

    ! Dynamic dispatch to a second concrete implementation
    stepper = OffsetOrb(10, 0)
    x4 = 1.0
    call stepper%step{real(4)}(2.0, x4)
    if (abs(x4 - 13.0) > 1.0e-6) error stop 6
    x8 = 5.0d0
    call stepper%step(1.5d0, x8)
    if (abs(x8 - 16.5d0) > 1.0d-12) error stop 7
    if (stepper%get_count() /= 2) error stop 8

    ! Multi-member type set {integer, real(8)} with assumed-shape array and out scalar
    accum = BiasAccum(100)
    call accum%sum_into([1, 2, 3, 4], itotal)
    if (itotal /= 110) error stop 9
    call accum%sum_into{real(8)}([1.5d0, 2.5d0], rtotal)
    if (abs(rtotal - 104.0d0) > 1.0d-12) error stop 10

    print *, "ok"
end program traits_runtime_generic_05
