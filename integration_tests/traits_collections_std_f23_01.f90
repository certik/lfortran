module traits_collections_std_f23_01_m
    use, intrinsic :: containers, only: List
    implicit none

    abstract interface :: IObserver
        subroutine update(self, t, h, p)
            pass, intent(inout) :: self
            real, intent(in)    :: t, h, p
        end subroutine update

        real function reading(self) result(r)
            pass, intent(in) :: self
        end function reading
    end interface

    type, sealed :: TempDisplay
        real :: last_t = 0.0
        real :: scale  = 1.0
    end type TempDisplay

    implements IObserver :: TempDisplay
        procedure :: update  => temp_update
        procedure :: reading => temp_reading
    end implements TempDisplay

    type, sealed :: SumDisplay
        real :: acc = 0.0
    end type SumDisplay

    implements IObserver :: SumDisplay
        procedure :: update  => sum_update
        procedure :: reading => sum_reading
    end implements SumDisplay

    type, sealed :: Subject
        private
        List{class(IObserver)} :: observers
    contains
        procedure :: attach     => subject_attach
        procedure :: count      => subject_count
        procedure :: capacity   => subject_capacity
        procedure :: notify_all => subject_notify_all
        procedure :: total      => subject_total
    end type Subject

contains

    subroutine temp_update(self, t, h, p)
        TempDisplay, intent(inout) :: self
        real, intent(in) :: t, h, p
        self%last_t = t * self%scale + 0.0 * (h + p)
    end subroutine temp_update

    real function temp_reading(self) result(r)
        TempDisplay, intent(in) :: self
        r = self%last_t
    end function temp_reading

    subroutine sum_update(self, t, h, p)
        SumDisplay, intent(inout) :: self
        real, intent(in) :: t, h, p
        self%acc = self%acc + t + h + p
    end subroutine sum_update

    real function sum_reading(self) result(r)
        SumDisplay, intent(in) :: self
        r = self%acc
    end function sum_reading

    subroutine subject_attach(self, obs)
        Subject, intent(inout) :: self
        class(IObserver), intent(in) :: obs
        call self%observers%append(obs)
    end subroutine subject_attach

    integer function subject_count(self) result(n)
        Subject, intent(in) :: self
        n = self%observers%size()
    end function subject_count

    integer function subject_capacity(self) result(c)
        Subject, intent(in) :: self
        c = self%observers%capacity()
    end function subject_capacity

    subroutine subject_notify_all(self, t, h, p)
        Subject, intent(inout) :: self
        real, intent(in) :: t, h, p
        class(IObserver) :: obs
        integer :: i
        do i = 1, self%observers%size()
            obs = self%observers%item(i)
            call obs%update(t, h, p)
            call self%observers%set_item(i, obs)
        end do
    end subroutine subject_notify_all

    real function subject_total(self) result(s)
        Subject, intent(in) :: self
        class(IObserver) :: obs
        integer :: i
        s = 0.0
        do i = 1, self%observers%size()
            obs = self%observers%item(i)
            s = s + obs%reading()
        end do
    end function subject_total

end module traits_collections_std_f23_01_m

program traits_collections_std_f23_01
    use traits_collections_std_f23_01_m
    implicit none

    Subject :: s1, s2
    integer :: i

    ! Append enough observers to trigger multiple reserve/move_alloc growths
    ! (initial capacity 4 -> 8 -> 16).
    do i = 1, 5
        call s1%attach(TempDisplay(0.0, real(i)))
        call s1%attach(SumDisplay(real(i)))
    end do

    if (s1%count() /= 10) error stop 1
    if (s1%capacity() < 10) error stop 2

    call s1%notify_all(2.0, 3.0, 5.0)
    ! TempDisplay readings: 2*(1+2+3+4+5) = 30.0
    ! SumDisplay readings: (1+10)+(2+10)+(3+10)+(4+10)+(5+10) = 65.0
    ! Total = 95.0
    if (abs(s1%total() - 95.0) > 1.0e-5) error stop 3

    ! Copy Subject and verify value-semantic independence.
    s2 = s1
    if (s2%count() /= 10) error stop 4
    call s2%notify_all(1.0, 0.0, 0.0)
    ! s1 unchanged (95.0); s2: TempDisplay = 1*(15) = 15, SumDisplay = 65 + 5 = 70 => 85.0
    if (abs(s1%total() - 95.0) > 1.0e-5) error stop 5
    if (abs(s2%total() - 85.0) > 1.0e-5) error stop 6

    print *, "ok"
end program traits_collections_std_f23_01
