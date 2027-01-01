! The second provider: same-named Coeffs and Tally types, implemented with
! passed objects named me and it in the last position; its Tally counts by ten.
module traits_runtime_view_argument_separate_01_b_m
    use iso_c_binding, only: c_ptr, c_loc, c_null_ptr
    use traits_runtime_view_argument_separate_01_estimates_m, only: IEstimates
    use traits_runtime_view_argument_separate_01_contracts_m, only: ICoeffs
    implicit none
    type(c_ptr) :: b_seen = c_null_ptr

    type :: Coeffs
        integer :: updates = 0
    end type Coeffs
    implements ICoeffs :: Coeffs
        procedure, pass(self) :: blend => b_blend
        procedure, pass(self) :: update => b_update
    end implements

    type :: Tally
        integer :: n = 0
    end type Tally
    implements IEstimates :: Tally
        procedure, pass(self) :: total => b_total
        procedure, pass(self) :: some_method => b_step
    end implements
contains
    subroutine b_update(self, estimates)
        class(Coeffs), intent(inout) :: self
        class(IEstimates), intent(inout) :: estimates
        self%updates = self%updates + 1
        call estimates%some_method()
    end subroutine b_update

    integer function b_blend(estimates, weight, self)
        class(IEstimates), intent(inout) :: estimates
        integer, intent(in) :: weight
        class(Coeffs), intent(in) :: self
        b_blend = weight + estimates%total() + 1000 * self%updates
        call estimates%some_method()
    end function b_blend

    subroutine b_step(self)
        class(Tally), target, intent(inout) :: self
        b_seen = c_loc(self%n)
        self%n = self%n + 10
    end subroutine b_step

    integer function b_total(self)
        class(Tally), intent(in) :: self
        b_total = self%n
    end function b_total
end module traits_runtime_view_argument_separate_01_b_m
