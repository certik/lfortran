module traits_factory_separate_01_ifaces
   abstract interface
      function ctor0{U}() result(res)
         type(U) :: res
      end function ctor0
   end interface

   abstract interface :: IResolve
      function resolve{AnyTrait::P}(self) result(res)
         pass,     intent(in)  :: self
         class(P), allocatable :: res
      end function resolve
   end interface

   abstract interface :: IFactory
      function create(self, c) result(res)
         pass, intent(in)  :: self
         class(IResolve), intent(in)  :: c
         class(*),        allocatable :: res
      end function create
   end interface
end module traits_factory_separate_01_ifaces
