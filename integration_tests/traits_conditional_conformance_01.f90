module traits_conditional_conformance_01_m
    use, intrinsic :: iso_fortran_env, only: int64
    use, intrinsic :: generics, only: Hasher, Equatable, Hashable, Comparable
    implicit none
    private
    public :: IObserver, LogObserver, Opaque, EqOnly, Box, same_pair

    abstract interface :: IObserver
        integer function id_val(self)
            pass, intent(in) :: self
        end function id_val
    end interface IObserver

    type, sealed, implements(IObserver) :: LogObserver
        integer :: tag = 0
    contains
        procedure :: id_val => log_id_val
    end type LogObserver

    type, sealed :: Opaque
        integer :: code = 0
    end type Opaque

    type, sealed :: EqOnly
        integer :: key = 0
    end type EqOnly

    implements Equatable :: EqOnly
        procedure, static :: operator(==) => eqonly_eq
    end implements EqOnly

    type, sealed :: Box{U}
        U :: val
    contains
        procedure :: get => box_get
    end type Box

    implements :: Box{U} with Equatable :: U
        procedure :: matches => box_matches, differs => box_differs
    end implements Box

    implements :: Box{U} with Comparable :: U
        procedure :: is_less_than => box_lt
    end implements Box

    implements Equatable :: Box{U} with Equatable :: U
        procedure, static :: operator(==) => box_eq
    end implements Box

    implements Hashable :: Box{U} with Hashable :: U
        procedure, static :: operator(==) => box_eq
        procedure         :: hash         => box_hash
    end implements Box

contains

    integer function log_id_val(self)
        type(LogObserver), intent(in) :: self
        log_id_val = self%tag
    end function log_id_val

    elemental function eqonly_eq(lhs, rhs) result(res)
        type(EqOnly), intent(in) :: lhs, rhs
        logical                  :: res
        res = (lhs%key == rhs%key)
    end function eqonly_eq

    function box_get(self) result(res)
        Box{U}, intent(in) :: self
        U                  :: res
        res = self%val
    end function box_get

    logical function box_matches(self, other) result(res)
        Box{U}, intent(in) :: self
        U,      intent(in) :: other
        res = (self%val == other)
    end function box_matches

    logical function box_differs(lhs, rhs) result(res)
        Box{U}, intent(in) :: lhs
        U,      intent(in) :: rhs
        res = (.not. (lhs%val == rhs))
    end function box_differs

    logical function box_lt(self, other) result(res)
        Box{U}, intent(in) :: self
        U,      intent(in) :: other
        res = (self%val < other)
    end function box_lt

    elemental function box_eq(lhs, rhs) result(res)
        Box{U}, intent(in) :: lhs, rhs
        logical            :: res
        res = (lhs%val == rhs%val)
    end function box_eq

    subroutine box_hash(self, state)
        Box{U}, intent(in)    :: self
        Hasher, intent(inout) :: state
        call self%val%hash(state)
    end subroutine box_hash

    logical function same_pair{Equatable :: T}(a, b) result(res)
        T, intent(in) :: a, b
        res = (a == b)
    end function same_pair

end module traits_conditional_conformance_01_m

program traits_conditional_conformance_01
    use, intrinsic :: iso_fortran_env, only: int64
    use, intrinsic :: generics, only: Hasher, Equatable, Hashable, Comparable
    use, intrinsic :: containers, only: List, Set, Dictionary, index_of, sort
    use traits_conditional_conformance_01_m
    implicit none

    ! Verify `with` remains a valid contextual identifier.
    integer :: with
    with = 42
    if (with /= 42) error stop 1

    call test_user_generic_box()
    call test_list_conditional()
    call test_nested_containers()
    call test_set_dict_conformance()

    print *, "ok"

contains

    subroutine test_user_generic_box()
        Box{integer} :: bi1, bi2, bi3
        Box{EqOnly}  :: be1, be2
        Box{Opaque}  :: bo
        Opaque       :: op_val
        Hasher       :: h1, h2
        bi1 = Box{integer}(10)
        bi2 = Box{integer}(20)
        bi3 = Box{integer}(10)
        if (.not. bi1%matches(10)) error stop 10
        if (bi1%matches(20)) error stop 11
        if (.not. bi1%differs(20)) error stop 11
        if (bi1%differs(10)) error stop 11
        if (.not. bi1%is_less_than(20)) error stop 12
        if (bi2%is_less_than(10)) error stop 13
        if (bi1 == bi2) error stop 14
        if (.not. (bi1 == bi3)) error stop 15
        if (.not. same_pair(bi1, bi3)) error stop 16
        call bi1%hash(h1)
        call bi3%hash(h2)
        if (h1%finalize() /= h2%finalize()) error stop 17

        be1 = Box{EqOnly}(EqOnly(7))
        be2 = Box{EqOnly}(EqOnly(7))
        if (.not. be1%matches(EqOnly(7))) error stop 18
        if (.not. (be1 == be2)) error stop 19
        if (.not. same_pair(be1, be2)) error stop 20

        bo = Box{Opaque}(Opaque(99))
        op_val = bo%get()
        if (op_val%code /= 99) error stop 21
    end subroutine test_user_generic_box

    subroutine test_list_conditional()
        List{integer}          :: xs, ys
        List{EqOnly}           :: eqs1, eqs2
        List{Opaque}           :: ops
        Opaque                 :: op_val
        List{class(IObserver)} :: subs
        class(IObserver), allocatable :: obs
        Hasher                 :: h1, h2

        xs = List{integer}([5, 1, 4, 2, 3])
        if (.not. xs%contains(4)) error stop 30
        if (xs%contains(99)) error stop 31
        if (xs%index_of(4) /= 3) error stop 32
        if (xs%index_of(99) /= 0) error stop 33
        if (index_of(xs, 4) /= 3) error stop 34

        call xs%sort()
        ys = List{integer}([1, 2, 3, 4, 5])
        if (.not. (xs == ys)) error stop 35
        if (.not. same_pair(xs, ys)) error stop 36
        call xs%hash(h1)
        call ys%hash(h2)
        if (h1%finalize() /= h2%finalize()) error stop 37

        ! Free sort still works too.
        ys = List{integer}([9, 7, 8])
        call sort(ys)
        if (.not. (ys == List{integer}([7, 8, 9]))) error stop 38

        ! List{EqOnly} gets contains, index_of, and == (but not sort or hash).
        call eqs1%append(EqOnly(1))
        call eqs1%append(EqOnly(2))
        call eqs2%append(EqOnly(1))
        call eqs2%append(EqOnly(2))
        if (.not. eqs1%contains(EqOnly(2))) error stop 39
        if (eqs1%index_of(EqOnly(2)) /= 2) error stop 40
        if (.not. (eqs1 == eqs2)) error stop 41

        ! List{Opaque} and List{class(IObserver)} work without Equatable/Comparable/Hashable.
        call ops%append(Opaque(11))
        call ops%append(Opaque(22))
        op_val = ops%item(2)
        if (ops%size() /= 2 .or. op_val%code /= 22) error stop 42

        call subs%append(LogObserver(101))
        call subs%append(LogObserver(202))
        if (subs%size() /= 2) error stop 43
        obs = subs%item(2)
        if (obs%id_val() /= 202) error stop 44
    end subroutine test_list_conditional

    subroutine test_nested_containers()
        Set{List{integer}}                :: s
        Dictionary{List{integer}, integer} :: d
        List{integer}                     :: k1, k2, k3

        k1 = List{integer}([1, 2])
        k2 = List{integer}([1, 2])
        k3 = List{integer}([2, 1])

        call s%insert(k1)
        call s%insert(k2)
        call s%insert(k3)
        if (s%size() /= 2) error stop 50
        if (.not. s%contains(List{integer}([1, 2]))) error stop 51
        if (.not. s%contains(List{integer}([2, 1]))) error stop 52
        if (s%contains(List{integer}([1, 3]))) error stop 53

        call d%insert(k1, 100)
        call d%insert(k3, 200)
        if (d%size() /= 2) error stop 54
        if (d%get(k2) /= 100) error stop 55
        if (d%get(k3) /= 200) error stop 56
    end subroutine test_nested_containers

    subroutine test_set_dict_conformance()
        Set{integer}                     :: s1, s2, s3
        Set{Set{integer}}                :: ss
        Dictionary{integer, integer}     :: d1, d2
        Set{Dictionary{integer, integer}} :: sd
        Dictionary{integer, EqOnly}      :: de1, de2
        Dictionary{integer, Opaque}      :: dop
        Opaque                           :: op_val
        Hasher                           :: h1, h2

        s1 = Set{integer}([1, 2, 3])
        s2 = Set{integer}([3, 1, 2])
        s3 = Set{integer}([1, 2, 4])
        if (.not. (s1 == s2)) error stop 60
        if (s1 == s3) error stop 61
        call s1%hash(h1)
        call s2%hash(h2)
        if (h1%finalize() /= h2%finalize()) error stop 62

        call ss%insert(s1)
        call ss%insert(s2)
        call ss%insert(s3)
        if (ss%size() /= 2) error stop 63
        if (.not. ss%contains(s2)) error stop 64

        call d1%insert(1, 10)
        call d1%insert(2, 20)
        call d2%insert(2, 20)
        call d2%insert(1, 10)
        if (.not. (d1 == d2)) error stop 65
        h1 = Hasher()
        h2 = Hasher()
        call d1%hash(h1)
        call d2%hash(h2)
        if (h1%finalize() /= h2%finalize()) error stop 66

        call sd%insert(d1)
        call sd%insert(d2)
        if (sd%size() /= 1) error stop 67
        if (.not. sd%contains(d2)) error stop 68

        call de1%insert(1, EqOnly(5))
        call de2%insert(1, EqOnly(5))
        if (.not. (de1 == de2)) error stop 69

        call dop%insert(1, Opaque(77))
        op_val = dop%get(1)
        if (op_val%code /= 77) error stop 70
    end subroutine test_set_dict_conformance

end program traits_conditional_conformance_01
