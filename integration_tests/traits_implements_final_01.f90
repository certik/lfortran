! Issue #19541: `final` statements in `implements` statements hosted in the
! module of their derived type, with and without traits, for a concrete and
! a generic type.

module traits_implements_final_01_contracts
   implicit none

   abstract interface :: IShow
      function show(self) result(res)
         pass, intent(in) :: self
         integer :: res
      end function show
   end interface
end module traits_implements_final_01_contracts

module traits_implements_final_01_types
   use traits_implements_final_01_contracts, only: IShow
   implicit none
   private
   public :: Plain, Shown, Map, plain_count, shown_count, map_count

   integer :: plain_count = 0, shown_count = 0, map_count = 0

   type :: Plain
      integer :: x = 0
   end type Plain

   implements :: Plain
      procedure :: get
      final     :: finalize_plain
   end implements Plain

   type :: Shown
      integer :: x = 0
   end type Shown

   implements IShow :: Shown
      procedure :: show
      final     :: finalize_shown
   end implements Shown

   type, sealed :: Map{AnyTrait :: T}
      private
      integer :: n = 0
   end type Map

   implements :: Map{AnyTrait :: T}
      procedure :: size
      final     :: finalize_map
   end implements Map

contains

   integer function get(self)
      class(Plain), intent(in) :: self
      get = self%x
   end function get

   subroutine finalize_plain(self)
      type(Plain), intent(inout) :: self
      plain_count = plain_count + self%x
   end subroutine finalize_plain

   integer function show(self)
      class(Shown), intent(in) :: self
      show = self%x
   end function show

   subroutine finalize_shown(self)
      type(Shown), intent(inout) :: self
      shown_count = shown_count + self%x
   end subroutine finalize_shown

   integer function size(self)
      type(Map{T}), intent(in) :: self
      size = self%n
   end function size

   subroutine finalize_map(self)
      type(Map{T}), intent(inout) :: self
      map_count = map_count + 1
   end subroutine finalize_map

end module traits_implements_final_01_types

program traits_implements_final_01
   use traits_implements_final_01_contracts, only: IShow
   use traits_implements_final_01_types, only: Plain, Shown, Map, &
      plain_count, shown_count, map_count
   implicit none

   call run()
   if (plain_count /= 3) error stop
   if (shown_count /= 5) error stop
   if (map_count /= 1) error stop
   print *, plain_count, shown_count, map_count

contains

   subroutine run()
      type(Plain) :: p
      type(Shown) :: s
      type(Map{IShow}) :: m
      p%x = 3
      s%x = 5
      if (p%get() /= 3) error stop
      if (s%show() /= 5) error stop
      if (m%size() /= 0) error stop
   end subroutine run

end program traits_implements_final_01
