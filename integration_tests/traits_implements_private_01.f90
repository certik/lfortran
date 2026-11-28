! Issue #19224: support `private` (and `public`) procedure bindings via
! `implements` statements hosted in the same module as their derived type.

module traits_implements_private_01_mod
   implicit none

   type :: MyType
      real :: arr(4) = [1., 2., 3., 4.]
   end type MyType

   implements :: MyType
      procedure, public  :: get_sum
      procedure, private :: summation
   end implements

contains

   function get_sum(self) result(res)
      class(MyType), intent(in) :: self
      real                      :: res
      call self%summation(res)
   end function get_sum

   subroutine summation(self, res)
      class(MyType), intent(in)    :: self
      real,          intent(inout) :: res
      res = sum(self%arr)
   end subroutine summation

end module traits_implements_private_01_mod

program traits_implements_private_01
   use traits_implements_private_01_mod
   implicit none

   type(MyType) :: obj
   real :: s
   obj = MyType()
   s = obj%get_sum()
   if (abs(s - 10.0) > 1e-6) error stop 1
end program traits_implements_private_01
