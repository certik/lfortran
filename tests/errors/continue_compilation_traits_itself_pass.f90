! Reject explicit type(itself) on passed-object (pass) dummy arguments in traits,
! while keeping type(itself) valid in non-receiver positions (e.g. operator(==)).
module traits_itself_pass_rules_m
    implicit none

    ! 1. Rejected: explicit type(itself) on pass receiver.
    abstract interface :: IBadPass
        integer function get(self)
            type(itself), pass, intent(in) :: self
        end function get
    end interface IBadPass

    ! 2. Rejected: explicit type(itself) split from pass attribute.
    abstract interface :: IBadSplitPass
        integer function get_split(self)
            type(itself), intent(in) :: self
            pass :: self
        end function get_split
    end interface IBadSplitPass

    ! 3. Accepted: bare pass on receiver, and type(itself) in non-receiver positions.
    abstract interface :: IGoodEq
        logical function operator(==)(lhs, rhs)
            type(itself), intent(in) :: lhs, rhs
        end function operator(==)
        integer function tag(self)
            pass, intent(in) :: self
        end function tag
    end interface IGoodEq
end module traits_itself_pass_rules_m
