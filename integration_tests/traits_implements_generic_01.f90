! Issue #19541: `generic` bindings in `implements` statements hosted in the
! module of their derived type. Without traits they are the type's generic
! bindings; in a trait implementation a generic binding implements the
! overloaded generic messages of its name, as in the DI container.

module traits_implements_generic_01_contracts
   implicit none

   abstract interface :: IShow
      function show(self) result(res)
         pass, intent(in) :: self
         integer :: res
      end function show
   end interface

   abstract interface :: ICount
      subroutine bump{AnyTrait :: P}(self, a)
         pass, intent(inout) :: self
         class(P), intent(in) :: a
      end subroutine bump
      subroutine bump{AnyTrait :: P}(self, a, b)
         pass, intent(inout) :: self
         class(P), intent(in) :: a, b
      end subroutine bump
   end interface
end module traits_implements_generic_01_contracts

module traits_implements_generic_01_types
   use traits_implements_generic_01_contracts, only: IShow, ICount
   implicit none
   private
   public :: Item, Acc, Counter

   type :: Item
      integer :: x = 0
   end type Item

   implements IShow :: Item
      procedure :: show
   end implements Item

   type :: Acc
      real :: s = 0
   end type Acc

   implements :: Acc
      generic   :: add => add_int, add_real
      generic   :: operator(+) => plus
      procedure :: add_int, add_real, plus
   end implements Acc

   type, sealed :: Counter
      integer :: n = 0
   end type Counter

   implements ICount :: Counter
      generic   :: bump => bump1, bump2
      procedure :: bump1, bump2
   end implements Counter

contains

   integer function show(self)
      class(Item), intent(in) :: self
      show = self%x
   end function show

   subroutine add_int(self, x)
      class(Acc), intent(inout) :: self
      integer, intent(in) :: x
      self%s = self%s + x
   end subroutine add_int

   subroutine add_real(self, x)
      class(Acc), intent(inout) :: self
      real, intent(in) :: x
      self%s = self%s + 10*x
   end subroutine add_real

   function plus(self, other) result(res)
      class(Acc), intent(in) :: self
      type(Acc), intent(in) :: other
      type(Acc) :: res
      res%s = self%s + other%s
   end function plus

   subroutine bump1{AnyTrait :: P}(self, a)
      type(Counter), intent(inout) :: self
      class(P), intent(in) :: a
      self%n = self%n + 1
   end subroutine bump1

   subroutine bump2{AnyTrait :: P}(self, a, b)
      type(Counter), intent(inout) :: self
      class(P), intent(in) :: a, b
      self%n = self%n + 10
   end subroutine bump2

end module traits_implements_generic_01_types

program traits_implements_generic_01
   use traits_implements_generic_01_contracts, only: IShow, ICount
   use traits_implements_generic_01_types, only: Item, Acc, Counter
   implicit none

   type(Acc) :: a, b, c
   type(Counter) :: k1, k2
   type(Item) :: it

   call a%add(1)
   call a%add(2.0)
   if (abs(a%s - 21) > 1e-6) error stop
   b%s = 4
   c = a + b
   if (abs(c%s - 25) > 1e-6) error stop

   call k1%bump{IShow}(it)
   call k1%bump{IShow}(it, it)
   if (k1%n /= 11) error stop
   call twice{Counter}(k2)
   if (k2%n /= 11) error stop
   print *, c%s, k1%n, k2%n

contains

   subroutine twice{ICount :: C}(x)
      type(C), intent(inout) :: x
      type(Item) :: i
      call x%bump{IShow}(i)
      call x%bump{IShow}(i, i)
   end subroutine twice

end program traits_implements_generic_01
