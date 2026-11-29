! Issue #19311: private helper procedure bindings in a local `implements`
! statement that also implements a trait (hosted in the same module as the
! derived type).

module traits_implements_private_02_mod
   implicit none

   abstract interface :: ISum
      function get_sum(self) result(res)
         pass, intent(in) :: self
         real :: res
      end function get_sum
   end interface

   type :: MyType
      real :: arr(4) = [1., 2., 3., 4.]
   end type MyType

   implements ISum :: MyType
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

end module traits_implements_private_02_mod

program traits_implements_private_02
   use traits_implements_private_02_mod
   implicit none

   type(MyType) :: obj
   class(ISum), allocatable :: s

   obj = MyType()
   if (abs(obj%get_sum() - 10.0) > 1.0e-5) error stop 1

   s = obj
   if (abs(s%get_sum() - 10.0) > 1.0e-5) error stop 2
end program traits_implements_private_02
