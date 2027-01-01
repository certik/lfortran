! LFortran traits extension test; GFortran does not accept this syntax.
! Runtime dispatch for trait objects containing closed type-set generic
! methods with intent(inout)/intent(out) assumed-shape arrays, optional
! scalar and allocatable array arguments, and allocatable arrays (issue #21906).
module traits_runtime_generic_07_m
    implicit none

    abstract interface :: IReal
        real(8)
    end interface

    abstract interface :: IRealMulti
        real(4) | real(8)
    end interface

    abstract interface :: IOdeRhsFunc
        subroutine func(self, x, y, yp)
            pass,    intent(in)  :: self
            real(8), intent(in)  :: x
            real(8), intent(in)  :: y(:)
            real(8), intent(out) :: yp(:)
        end subroutine func
    end interface

    abstract interface :: IOrbitIntegrator
        subroutine integrate{IReal::R}(self, rhs, nout, y, ti, tf, relerr, abserr, yout)
            pass,                           intent(in)    :: self
            class(IOdeRhsFunc),             intent(in)    :: rhs
            integer,                        intent(in)    :: nout
            type(R),                        intent(inout) :: ti, tf
            type(R),                        intent(inout) :: relerr, abserr
            type(R),                        intent(inout) :: y(:)
            type(R), optional, allocatable, intent(out)   :: yout(:,:)
        end subroutine integrate
    end interface

    abstract interface :: IMultiIntegrator
        subroutine step{IRealMulti::R}(self, rhs, nout, y, ti, tf, scale, yout)
            pass,                           intent(in)    :: self
            class(IOdeRhsFunc),             intent(in)    :: rhs
            integer,                        intent(in)    :: nout
            type(R),                        intent(inout) :: y(:)
            type(R),                        intent(inout) :: ti, tf
            type(R), optional,              intent(in)    :: scale
            type(R), optional, allocatable, intent(out)   :: yout(:,:)
        end subroutine step
        subroutine update_alloc{IRealMulti::R}(self, src, buf)
            pass,                 intent(in)    :: self
            type(R), allocatable, intent(in)    :: src(:)
            type(R), allocatable, intent(inout) :: buf(:)
        end subroutine update_alloc
    end interface

    type, sealed :: ProblemSetup
        class(IOrbitIntegrator), allocatable :: orb
    end type ProblemSetup

    type :: LinearRhs
        real(8) :: rate
    end type LinearRhs

    type :: EulerOrb
        real(8) :: dt
    end type EulerOrb

    type :: DoubleStepOrb
        real(8) :: dt
    end type DoubleStepOrb

    implements IOdeRhsFunc :: LinearRhs
        procedure, pass :: func => linear_rhs_func
    end implements

    implements IOrbitIntegrator :: EulerOrb
        procedure, pass :: integrate => euler_integrate
    end implements

    implements IMultiIntegrator :: EulerOrb
        procedure, pass :: step => euler_step
        procedure, pass :: update_alloc => euler_update_alloc
    end implements

    implements IMultiIntegrator :: DoubleStepOrb
        procedure, pass :: step => double_step
        procedure, pass :: update_alloc => double_update_alloc
    end implements

    logical :: last_yout_present = .false.
    logical :: last_yout_allocated_on_entry = .true.
    logical :: last_scale_present = .false.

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

    subroutine euler_integrate{IReal::R}(self, rhs, nout, y, ti, tf, relerr, abserr, yout)
        class(EulerOrb),                 intent(in)    :: self
        class(IOdeRhsFunc),             intent(in)    :: rhs
        integer,                        intent(in)    :: nout
        type(R),                        intent(inout) :: ti, tf
        type(R),                        intent(inout) :: relerr, abserr
        type(R),                        intent(inout) :: y(:)
        type(R), optional, allocatable, intent(out)   :: yout(:,:)
        real(8) :: y8(size(y)), yp8(size(y)), x8
        integer :: k, i

        last_yout_present = present(yout)
        if (present(yout)) then
            last_yout_allocated_on_entry = allocated(yout)
            allocate(yout(size(y), nout))
        else
            last_yout_allocated_on_entry = .false.
        end if

        do k = 1, nout
            x8 = ti
            x8 = x8 + real(k - 1, 8) * self%dt
            do i = 1, size(y)
                y8(i) = y(i)
            end do
            call rhs%func(x8, y8, yp8)
            do i = 1, size(y)
                y(i) = y(i) + self%dt * yp8(i)
            end do
            if (present(yout)) then
                do i = 1, size(y)
                    yout(i, k) = y(i)
                end do
            end if
        end do
        tf = ti + real(nout, 8) * self%dt
        ti = tf
        relerr = relerr * 0.5d0
        abserr = abserr * 0.25d0
    end subroutine euler_integrate

    subroutine euler_step{IRealMulti::R}(self, rhs, nout, y, ti, tf, scale, yout)
        class(EulerOrb),                 intent(in)    :: self
        class(IOdeRhsFunc),             intent(in)    :: rhs
        integer,                        intent(in)    :: nout
        type(R),                        intent(inout) :: y(:)
        type(R),                        intent(inout) :: ti, tf
        type(R), optional,              intent(in)    :: scale
        type(R), optional, allocatable, intent(out)   :: yout(:,:)
        real(8) :: y8(size(y)), yp8(size(y)), x8, s8
        integer :: k, i

        last_scale_present = present(scale)
        if (present(scale)) then
            s8 = scale
        else
            s8 = 1.0d0
        end if

        last_yout_present = present(yout)
        if (present(yout)) then
            last_yout_allocated_on_entry = allocated(yout)
            allocate(yout(size(y), nout))
        else
            last_yout_allocated_on_entry = .false.
        end if

        do k = 1, nout
            x8 = ti
            x8 = x8 + real(k - 1, 8) * self%dt
            do i = 1, size(y)
                y8(i) = y(i)
            end do
            call rhs%func(x8, y8, yp8)
            do i = 1, size(y)
                y(i) = y(i) + (self%dt * s8) * yp8(i)
            end do
            if (present(yout)) then
                do i = 1, size(y)
                    yout(i, k) = y(i)
                end do
            end if
        end do
        tf = ti + real(nout, 8) * self%dt
    end subroutine euler_step

    subroutine double_step{IRealMulti::R}(self, rhs, nout, y, ti, tf, scale, yout)
        class(DoubleStepOrb),            intent(in)    :: self
        class(IOdeRhsFunc),             intent(in)    :: rhs
        integer,                        intent(in)    :: nout
        type(R),                        intent(inout) :: y(:)
        type(R),                        intent(inout) :: ti, tf
        type(R), optional,              intent(in)    :: scale
        type(R), optional, allocatable, intent(out)   :: yout(:,:)
        real(8) :: y8(size(y)), yp8(size(y)), x8, s8
        integer :: k, i

        last_scale_present = present(scale)
        if (present(scale)) then
            s8 = scale
        else
            s8 = 1.0d0
        end if

        last_yout_present = present(yout)
        if (present(yout)) then
            last_yout_allocated_on_entry = allocated(yout)
            allocate(yout(size(y), nout))
        else
            last_yout_allocated_on_entry = .false.
        end if

        do k = 1, nout
            x8 = ti
            x8 = x8 + real(k - 1, 8) * (2.0d0 * self%dt)
            do i = 1, size(y)
                y8(i) = y(i)
            end do
            call rhs%func(x8, y8, yp8)
            do i = 1, size(y)
                y(i) = y(i) + (2.0d0 * self%dt * s8) * yp8(i)
            end do
            if (present(yout)) then
                do i = 1, size(y)
                    yout(i, k) = y(i)
                end do
            end if
        end do
        tf = ti + real(nout, 8) * (2.0d0 * self%dt)
    end subroutine double_step

    subroutine euler_update_alloc{IRealMulti::R}(self, src, buf)
        class(EulerOrb),       intent(in)    :: self
        type(R), allocatable, intent(in)    :: src(:)
        type(R), allocatable, intent(inout) :: buf(:)
        integer :: i
        if (allocated(buf)) deallocate(buf)
        allocate(buf(size(src)))
        do i = 1, size(src)
            buf(i) = src(i) + self%dt
        end do
    end subroutine euler_update_alloc

    subroutine double_update_alloc{IRealMulti::R}(self, src, buf)
        class(DoubleStepOrb),  intent(in)    :: self
        type(R), allocatable, intent(in)    :: src(:)
        type(R), allocatable, intent(inout) :: buf(:)
        integer :: i
        if (allocated(buf)) deallocate(buf)
        allocate(buf(size(src)))
        do i = 1, size(src)
            buf(i) = src(i) + 2.0d0 * self%dt
        end do
    end subroutine double_update_alloc

end module traits_runtime_generic_07_m

program traits_runtime_generic_07
    use traits_runtime_generic_07_m
    implicit none

    type(ProblemSetup) :: setup
    type(LinearRhs) :: rhs
    class(IMultiIntegrator), allocatable :: multi
    real(8) :: y(2), ti, tf, relerr, abserr
    real(8), allocatable :: yout(:,:), hist(:,:)
    real(4) :: y4(2), ti4, tf4
    real(4), allocatable :: hist4(:,:), src4(:), buf4(:)
    real(8), allocatable :: src8(:), buf8(:)

    rhs = LinearRhs(2.0d0)
    setup%orb = EulerOrb(0.5d0)

    ! 1a. IOrbitIntegrator with yout present (initially unallocated)
    y = [1.0d0, 3.0d0]
    ti = 0.0d0
    tf = -1.0d0
    relerr = 1.0d-4
    abserr = 1.0d-6
    call setup%orb%integrate{real(8)}(rhs, 2, y, ti, tf, relerr, abserr, yout)
    if (.not. last_yout_present) error stop 1
    if (last_yout_allocated_on_entry) error stop 2
    if (.not. allocated(yout)) error stop 3
    if (size(yout, 1) /= 2 .or. size(yout, 2) /= 2) error stop 4
    ! k=1: x=0, yp=[2,6], y=[2,6]
    ! k=2: x=0.5, yp=[4.5, 12.5], y=[4.25, 12.25]
    if (abs(yout(1, 1) - 2.0d0) > 1.0d-12) error stop 5
    if (abs(yout(2, 1) - 6.0d0) > 1.0d-12) error stop 6
    if (abs(yout(1, 2) - 4.25d0) > 1.0d-12) error stop 7
    if (abs(yout(2, 2) - 12.25d0) > 1.0d-12) error stop 8
    if (abs(y(1) - 4.25d0) > 1.0d-12) error stop 9
    if (abs(y(2) - 12.25d0) > 1.0d-12) error stop 10
    if (abs(ti - 1.0d0) > 1.0d-12) error stop 11
    if (abs(tf - 1.0d0) > 1.0d-12) error stop 12
    if (abs(relerr - 0.5d-4) > 1.0d-16) error stop 13
    if (abs(abserr - 0.25d-6) > 1.0d-16) error stop 14

    ! 1b. IOrbitIntegrator with yout already allocated (intent(out) must deallocate on entry)
    y = [1.0d0, 3.0d0]
    ti = 0.0d0
    tf = -1.0d0
    relerr = 2.0d-4
    abserr = 4.0d-6
    yout = -999.0d0
    call setup%orb%integrate{real(8)}(rhs, 1, y, ti, tf, relerr, abserr, yout)
    if (.not. last_yout_present) error stop 15
    if (last_yout_allocated_on_entry) error stop 16
    if (.not. allocated(yout)) error stop 17
    if (size(yout, 1) /= 2 .or. size(yout, 2) /= 1) error stop 18
    if (abs(yout(1, 1) - 2.0d0) > 1.0d-12) error stop 19
    if (abs(yout(2, 1) - 6.0d0) > 1.0d-12) error stop 20

    ! 1c. IOrbitIntegrator with yout omitted
    y = [1.0d0, 3.0d0]
    ti = 0.0d0
    tf = -1.0d0
    relerr = 1.0d-4
    abserr = 1.0d-6
    call setup%orb%integrate{real(8)}(rhs, 2, y, ti, tf, relerr, abserr)
    if (last_yout_present) error stop 21
    if (abs(y(1) - 4.25d0) > 1.0d-12) error stop 22
    if (abs(y(2) - 12.25d0) > 1.0d-12) error stop 23
    if (abs(tf - 1.0d0) > 1.0d-12) error stop 24

    ! 1d. IOrbitIntegrator with keyword argument yout=hist
    y = [1.0d0, 3.0d0]
    ti = 0.0d0
    tf = -1.0d0
    relerr = 1.0d-4
    abserr = 1.0d-6
    call setup%orb%integrate{real(8)}(rhs, 2, y, ti, tf, relerr, abserr, yout=hist)
    if (.not. last_yout_present) error stop 25
    if (.not. allocated(hist)) error stop 26
    if (size(hist, 1) /= 2 .or. size(hist, 2) /= 2) error stop 27
    if (abs(hist(1, 2) - 4.25d0) > 1.0d-12) error stop 28
    if (abs(hist(2, 2) - 12.25d0) > 1.0d-12) error stop 29

    ! 2. Multi-member type set {real(4) | real(8)} with EulerOrb
    multi = EulerOrb(0.5d0)

    ! 2a. real(4) with scale omitted and yout=hist4 by keyword
    y4 = [1.0, 3.0]
    ti4 = 0.0
    tf4 = -1.0
    call multi%step{real(4)}(rhs, 2, y4, ti4, tf4, yout=hist4)
    if (last_scale_present) error stop 30
    if (.not. last_yout_present) error stop 31
    if (.not. allocated(hist4)) error stop 32
    if (abs(hist4(1, 2) - 4.25) > 1.0e-5) error stop 33
    if (abs(hist4(2, 2) - 12.25) > 1.0e-5) error stop 34
    if (abs(y4(1) - 4.25) > 1.0e-5) error stop 35
    if (abs(tf4 - 1.0) > 1.0e-5) error stop 36

    ! 2b. real(4) with scale present and yout omitted (inferred type parameter)
    y4 = [1.0, 3.0]
    ti4 = 0.0
    tf4 = -1.0
    call multi%step(rhs, 1, y4, ti4, tf4, scale=2.0)
    if (.not. last_scale_present) error stop 37
    if (last_yout_present) error stop 38
    ! dt*scale = 1.0, yp = [2, 6], y = [3, 9]
    if (abs(y4(1) - 3.0) > 1.0e-5) error stop 39
    if (abs(y4(2) - 9.0) > 1.0e-5) error stop 40

    ! 2c. real(8) with both optional arguments present
    y = [1.0d0, 3.0d0]
    ti = 0.0d0
    tf = -1.0d0
    call multi%step{real(8)}(rhs, 1, y, ti, tf, 2.0d0, hist)
    if (.not. last_scale_present) error stop 41
    if (.not. last_yout_present) error stop 42
    if (last_yout_allocated_on_entry) error stop 43
    if (size(hist, 1) /= 2 .or. size(hist, 2) /= 1) error stop 44
    if (abs(hist(1, 1) - 3.0d0) > 1.0d-12) error stop 45
    if (abs(hist(2, 1) - 9.0d0) > 1.0d-12) error stop 46

    ! 2d. Dynamic dispatch switch to DoubleStepOrb + allocatable intent(in)/(inout)
    multi = DoubleStepOrb(0.5d0)
    y4 = [1.0, 3.0]
    ti4 = 0.0
    tf4 = -1.0
    call multi%step{real(4)}(rhs, 1, y4, ti4, tf4)
    if (last_scale_present) error stop 47
    if (last_yout_present) error stop 48
    ! 2*dt = 1.0, yp = [2, 6], y = [3, 9]
    if (abs(y4(1) - 3.0) > 1.0e-5) error stop 49
    if (abs(y4(2) - 9.0) > 1.0e-5) error stop 50
    if (abs(tf4 - 1.0) > 1.0e-5) error stop 51

    allocate(src4(3))
    src4 = [1.0, 2.0, 3.0]
    allocate(buf4(1))
    buf4 = [-1.0]
    call multi%update_alloc{real(4)}(src4, buf4)
    if (.not. allocated(buf4) .or. size(buf4) /= 3) error stop 52
    if (abs(buf4(1) - 2.0) > 1.0e-5 .or. abs(buf4(3) - 4.0) > 1.0e-5) error stop 53

    allocate(src8(2))
    src8 = [10.0d0, 20.0d0]
    call multi%update_alloc{real(8)}(src8, buf8)
    if (.not. allocated(buf8) .or. size(buf8) /= 2) error stop 54
    if (abs(buf8(1) - 11.0d0) > 1.0d-12 .or. abs(buf8(2) - 21.0d0) > 1.0d-12) error stop 55

    print *, "PASS"
end program traits_runtime_generic_07
