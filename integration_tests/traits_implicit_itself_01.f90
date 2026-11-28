! Issue #19184: passed-object arguments in traits can be declared without
! explicit `type(itself)` (e.g. `pass, intent(in) :: self`, `pass, intent(inout) :: self`,
! `pass, intent(out) :: self`, `intent(in), pass :: self`, and non-first position).

module traits_implicit_itself_01_mod
   implicit none

   abstract interface :: ICounter
      subroutine reset(self)
         pass, intent(out) :: self
      end subroutine reset

      subroutine add(delta, obj)
         integer, intent(in) :: delta
         pass, intent(inout) :: obj
      end subroutine add

      integer function get(self)
         intent(in), pass :: self
      end function get
   end interface

   abstract interface :: ILogger
      subroutine log(self, total)
         pass, intent(in) :: self
         integer, intent(inout) :: total
      end subroutine log

      subroutine touch(self)
         pass :: self
      end subroutine touch
   end interface

   type, sealed, implements(ICounter + ILogger) :: Counter
      integer :: value = 0
   contains
      procedure :: reset => counter_reset
      procedure, pass(obj) :: add => counter_add
      procedure :: get => counter_get
      procedure :: log => counter_log
      procedure :: touch => counter_touch
   end type Counter

contains

   subroutine counter_reset(self)
      type(Counter), intent(out) :: self
      self%value = 0
   end subroutine counter_reset

   subroutine counter_add(delta, obj)
      integer, intent(in) :: delta
      type(Counter), intent(inout) :: obj
      obj%value = obj%value + delta
   end subroutine counter_add

   integer function counter_get(self)
      type(Counter), intent(in) :: self
      counter_get = self%value
   end function counter_get

   subroutine counter_log(self, total)
      type(Counter), intent(in) :: self
      integer, intent(inout) :: total
      total = total + self%value
   end subroutine counter_log

   subroutine counter_touch(self)
      type(Counter) :: self
      self%value = self%value + 1
   end subroutine counter_touch

   subroutine bump_generic{ICounter :: T}(x, d)
      type(T), intent(inout) :: x
      integer, intent(in) :: d
      call x%add(d)
   end subroutine bump_generic

   subroutine use_runtime(c, total)
      class(ICounter), intent(inout) :: c
      integer, intent(inout) :: total
      call c%add(5)
      total = c%get()
   end subroutine use_runtime

end module traits_implicit_itself_01_mod

program traits_implicit_itself_01
   use traits_implicit_itself_01_mod
   implicit none

   type(Counter) :: c
   class(ILogger), allocatable :: lg
   integer :: total

   call c%reset()
   call bump_generic(c, 7)
   if (c%get() /= 7) error stop 1

   total = 0
   call use_runtime(c, total)
   if (total /= 12) error stop 2

   lg = c
   call lg%log(total)
   if (total /= 24) error stop 3
   call lg%touch()
   call lg%log(total)
   if (total /= 37) error stop 4
end program traits_implicit_itself_01
