! The second provider: a same-named Counter with a default-initialized scale,
! implemented with passed objects named me and it in the last position.
module traits_receiver_intent_separate_01_b_m
    use iso_c_binding, only: c_ptr, c_loc, c_null_ptr
    use traits_receiver_intent_separate_01_contracts_m, only: ICounter
    implicit none
    type(c_ptr) :: b_bump_seen = c_null_ptr, b_reset_seen = c_null_ptr
    type :: Counter
        integer :: n = 0
        integer :: scale = 2
    end type Counter
    implements ICounter :: Counter
        procedure, pass(self) :: reset => b_reset
        procedure, pass(self) :: bump => b_bump
        procedure, pass(self) :: take => b_take
        procedure, pass(self) :: value => b_value
    end implements Counter
contains
    integer function b_value(self)
        class(Counter), intent(in) :: self
        b_value = self%scale * self%n
    end function b_value
    subroutine b_bump(self, by)
        class(Counter), intent(inout), target :: self
        integer, intent(in) :: by
        b_bump_seen = c_loc(self%n)
        self%n = self%n + by
    end subroutine b_bump
    integer function b_take(self)
        class(Counter), intent(inout) :: self
        b_take = self%scale * self%n
        self%n = 0
    end function b_take
    subroutine b_reset(seed, self)
        integer, intent(in) :: seed
        class(Counter), intent(out), target :: self
        if (self%n /= 0 .or. self%scale /= 2) error stop 721
        b_reset_seen = c_loc(self%n)
        self%n = seed
    end subroutine b_reset
end module traits_receiver_intent_separate_01_b_m
