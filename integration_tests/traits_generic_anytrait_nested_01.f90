! Regression test for issue #21577:
! Nested generic derived type with an AnyTrait parameter (`Entry{U}` inside
! `Array{AnyTrait::U}`), including structure construction `Entry{U}(val)` in
! an array constructor `[self%elements, Entry{U}(val)]` inside a type-bound
! procedure instantiated in another module.
module traits_generic_anytrait_nested_01_iobserver
   implicit none
   abstract interface :: IObserver
      subroutine update(self, t, h, p)
         pass, intent(inout) :: self
         real, intent(in)    :: t, h, p
      end subroutine update
   end interface
end module traits_generic_anytrait_nested_01_iobserver

module traits_generic_anytrait_nested_01_array
   implicit none
   type, public :: Entry{AnyTrait::U}
      class(U), allocatable :: elem
   end type Entry

   type, public, sealed :: Array{AnyTrait::U}
      private
      logical :: start = .true.
      type(Entry{U}), allocatable :: elements(:)
   contains
      procedure :: append
      procedure :: count => array_count
      procedure :: get => array_get
   end type Array
contains
   subroutine append(self, val)
      type(Array{U}), intent(inout) :: self
      class(U),       intent(in)    :: val
      if (self%start) then
         allocate(Entry{U} :: self%elements(1))
         self%elements(1)%elem = val
         self%start = .false.
      else
         self%elements = [self%elements, Entry{U}(val)]
      end if
   end subroutine append

   integer function array_count(self)
      type(Array{U}), intent(in) :: self
      if (self%start) then
         array_count = 0
      else
         array_count = size(self%elements)
      end if
   end function array_count

   function array_get(self, idx) result(res)
      type(Array{U}), intent(in) :: self
      integer,        intent(in) :: idx
      class(U), allocatable      :: res
      res = self%elements(idx)%elem
   end function array_get
end module traits_generic_anytrait_nested_01_array

module traits_generic_anytrait_nested_01_subject
   use traits_generic_anytrait_nested_01_iobserver, only: IObserver
   use traits_generic_anytrait_nested_01_array,     only: Array
   implicit none

   type, sealed :: Subject
      type(Array{IObserver}) :: observers
   contains
      procedure :: add_observer
      procedure :: notify_all
   end type Subject
contains
   subroutine add_observer(self, obs)
      type(Subject), intent(inout) :: self
      class(IObserver), intent(in) :: obs
      call self%observers%append(obs)
   end subroutine add_observer

   subroutine notify_all(self, t, h, p)
      type(Subject), intent(inout) :: self
      real, intent(in) :: t, h, p
      class(IObserver), allocatable :: obs
      integer :: i, n
      n = self%observers%count()
      do i = 1, n
         obs = self%observers%get(i)
         call obs%update(t, h, p)
      end do
   end subroutine notify_all
end module traits_generic_anytrait_nested_01_subject

module traits_generic_anytrait_nested_01_impls
   use traits_generic_anytrait_nested_01_iobserver, only: IObserver
   implicit none

   real, public :: log_temp = 0.0
   real, public :: log_hum_pres = 0.0
   integer, public :: call_count = 0

   type, sealed, implements(IObserver) :: TempDisplay
      real :: offset = 0.0
   contains
      procedure, pass :: update => temp_update
   end type TempDisplay

   type, sealed, implements(IObserver) :: StatsDisplay
      real :: weight = 1.0
   contains
      procedure, pass :: update => stats_update
   end type StatsDisplay
contains
   subroutine temp_update(self, t, h, p)
      type(TempDisplay), intent(inout) :: self
      real, intent(in) :: t, h, p
      log_temp = log_temp + (t + self%offset)
      call_count = call_count + 1
   end subroutine temp_update

   subroutine stats_update(self, t, h, p)
      type(StatsDisplay), intent(inout) :: self
      real, intent(in) :: t, h, p
      log_hum_pres = log_hum_pres + self%weight * (h + p)
      call_count = call_count + 1
   end subroutine stats_update
end module traits_generic_anytrait_nested_01_impls

program traits_generic_anytrait_nested_01
   use traits_generic_anytrait_nested_01_subject, only: Subject
   use traits_generic_anytrait_nested_01_impls,   only: TempDisplay, StatsDisplay, &
      log_temp, log_hum_pres, call_count
   implicit none

   type(Subject)      :: weather
   type(TempDisplay)  :: td1, td2
   type(StatsDisplay) :: sd1

   td1 = TempDisplay(1.5)
   sd1 = StatsDisplay(2.0)
   td2 = TempDisplay(3.5)

   call weather%add_observer(td1)
   call weather%add_observer(sd1)
   call weather%add_observer(td2)

   if (weather%observers%count() /= 3) error stop 1

   call weather%notify_all(20.0, 50.0, 1000.0)

   if (call_count /= 3) error stop 2
   ! td1: 20.0 + 1.5 = 21.5; td2: 20.0 + 3.5 = 23.5 -> sum = 45.0
   if (abs(log_temp - 45.0) > 1.0e-5) error stop 3
   ! sd1: 2.0 * (50.0 + 1000.0) = 2100.0
   if (abs(log_hum_pres - 2100.0) > 1.0e-5) error stop 4
   print *, "ok", call_count, log_temp, log_hum_pres
end program traits_generic_anytrait_nested_01
