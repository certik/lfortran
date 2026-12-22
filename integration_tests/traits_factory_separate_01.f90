module traits_factory_separate_01_resolver
   use traits_factory_separate_01_ifaces, only: IResolve
   implicit none

   type, sealed :: DummyResolver
   end type DummyResolver

   implements IResolve :: DummyResolver
      procedure :: resolve => dummy_resolve
   end implements
contains
   function dummy_resolve{AnyTrait::P}(self) result(res)
      type(DummyResolver), intent(in) :: self
      class(P), allocatable :: res
   end function dummy_resolve
end module traits_factory_separate_01_resolver

program traits_factory_separate_01
   use traits_factory_separate_01_container, only: Factory
   use traits_factory_separate_01_resolver, only: DummyResolver
   implicit none

   type, sealed :: Widget
      integer :: val = 0
   end type Widget

   type(Factory) :: f
   type(DummyResolver) :: r
   class(*), allocatable :: obj

   f = Factory(make_widget)
   obj = f%make(r)
   select type (obj)
   type is (Widget)
      if (obj%val /= 42) error stop 1
   class default
      error stop 2
   end select
   print *, "ok"

contains

   function make_widget() result(res)
      type(Widget) :: res
      res%val = 42
   end function make_widget

end program traits_factory_separate_01
