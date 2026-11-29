! Issue #19345: calling type-bound procedures on values of generic derived
! types whose type arguments are generic parameters (including trait
! parameters via `AnyTrait`).

module traits_generic_member_call_01_mod
   implicit none

   abstract interface :: IService
      integer function code(self)
         pass, intent(in) :: self
      end function code
   end interface

   type, sealed, implements(IService) :: ServiceA
      integer :: id = 7
   contains
      procedure :: code => service_a_code
   end type ServiceA

   type, sealed :: Entry{AnyTrait :: T}
      character(:), allocatable :: key
      type(Entry{T}), pointer   :: next => null()
   contains
      procedure :: is_key
   end type Entry

   type, sealed :: HashMap{AnyTrait :: T}
      private
      type(Entry{T}), pointer :: buckets(:) => null()
   contains
      procedure :: init_bucket
      procedure :: contains_key
   end type HashMap

   abstract interface
      function ctor0{U}() result(res)
         type(U) :: res
      end function ctor0
   end interface

   type :: Runner{U}
      procedure(ctor0{U}), pointer, nopass :: ctor => null()
   contains
      procedure :: get
   end type Runner

contains

   integer function service_a_code(self)
      type(ServiceA), intent(in) :: self
      service_a_code = self%id
   end function service_a_code

   function is_key(self, key) result(res)
      type(Entry{T}), intent(in) :: self
      character(*),   intent(in) :: key
      logical                    :: res
      if (allocated(self%key) .and. self%key == key) then
         res = .true.
      else
         res = .false.
      end if
   end function is_key

   subroutine init_bucket(self, key)
      type(HashMap{T}), intent(inout) :: self
      character(*),     intent(in)    :: key
      allocate(self%buckets(1))
      self%buckets(1)%key = key
   end subroutine init_bucket

   function contains_key(self, key) result(res)
      type(HashMap{T}), intent(in) :: self
      character(*),     intent(in) :: key
      logical                      :: res
      res = .false.
      if (associated(self%buckets)) then
         res = self%buckets(1)%is_key(key)
      end if
   end function contains_key

   function get(self) result(y)
      class(Runner{U}), intent(in) :: self
      type(U) :: y
      y = self%ctor()
   end function get

   function run_generic{U}(ctor) result(y)
      procedure(ctor0{U}) :: ctor
      type(U) :: y
      type(Runner{U}) :: r
      r = Runner(ctor)
      y = r%get()
   end function run_generic

   function make_service_a() result(res)
      type(ServiceA) :: res
      res%id = 42
   end function make_service_a

end module traits_generic_member_call_01_mod

program traits_generic_member_call_01
   use traits_generic_member_call_01_mod
   implicit none

   type(HashMap{IService}) :: hm
   type(ServiceA) :: svc

   if (hm%contains_key("alpha")) error stop 1
   call hm%init_bucket("alpha")
   if (.not. hm%contains_key("alpha")) error stop 2
   if (hm%contains_key("beta")) error stop 3

   svc = run_generic(make_service_a)
   if (svc%code() /= 42) error stop 4
end program traits_generic_member_call_01
