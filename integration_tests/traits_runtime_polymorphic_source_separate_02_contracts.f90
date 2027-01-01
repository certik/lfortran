module traits_runtime_polymorphic_source_separate_02_contracts_m
    implicit none
    abstract interface :: IRhs
        subroutine eval(self, y, yp)
            pass, intent(in) :: self
            real(8), intent(in) :: y(:)
            real(8), intent(out) :: yp(:)
        end subroutine
        real(8) function stiffness(self)
            pass, intent(in) :: self
        end function
        subroutine tune(self, k)
            pass, intent(inout) :: self
            real(8), intent(in) :: k
        end subroutine
    end interface
end module
