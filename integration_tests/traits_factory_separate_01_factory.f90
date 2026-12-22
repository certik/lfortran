module traits_factory_separate_01_factory0
   use traits_factory_separate_01_ifaces
   type, sealed :: Factory0{U}
      procedure(ctor0{U}), pointer, nopass :: ctor => null()
   end type Factory0

   implements IFactory :: Factory0{U}
      procedure :: create => create0
   end implements
contains
   function create0(self, c) result(res)
      type(Factory0{U}), intent(in)  :: self
      class(IResolve),   intent(in)  :: c
      class(*),          allocatable :: res
      res = self%ctor()
   end function create0
end module traits_factory_separate_01_factory0

module traits_factory_separate_01_factory
   use traits_factory_separate_01_ifaces
   use traits_factory_separate_01_factory0
   type, sealed :: Factory
      private
      class(IFactory), allocatable :: box
   contains
      initial :: init0
      procedure :: make => factory_make
   end type Factory
contains
   function init0{U}(ctor) result(self)
      procedure(ctor0{U}) :: ctor
      type(Factory)       :: self
      self%box = Factory0(ctor)
   end function init0

   function factory_make(self, c) result(res)
      type(Factory), intent(in)    :: self
      class(IResolve), intent(in)  :: c
      class(*),        allocatable :: res
      res = self%box%create(c)
   end function factory_make
end module traits_factory_separate_01_factory
