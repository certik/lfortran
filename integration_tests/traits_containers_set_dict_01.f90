module traits_containers_set_dict_01_m
    use generics, only: Hasher, Hashable
    use containers, only: List, Set, Dictionary
    implicit none

    ! DI Container pattern (Sect. 4.5)
    abstract interface :: IFactory
        integer function create(self, seed) result(val)
            pass, intent(in) :: self
            integer, intent(in) :: seed
        end function create
    end interface IFactory

    type, sealed :: OffsetFactory
        integer :: offset = 0
    end type OffsetFactory

    implements IFactory :: OffsetFactory
        procedure :: create => offset_factory_create
    end implements OffsetFactory

    type, sealed :: ScaleFactory
        integer :: scale = 1
    end type ScaleFactory

    implements IFactory :: ScaleFactory
        procedure :: create => scale_factory_create
    end implements ScaleFactory

    type, sealed :: DIContainer
        private
        Dictionary{class(character(len=:)), class(IFactory)} :: factories
    contains
        procedure :: register => di_register
        procedure :: resolve => di_resolve
        procedure :: try_resolve => di_try_resolve
        procedure :: has => di_has
    end type DIContainer

    ! Custom Hashable user derived type as key
    type, sealed :: Coord
        integer :: x = 0
        integer :: y = 0
    end type Coord

    implements Hashable :: Coord
        procedure, static :: operator(==) => coord_eq
        procedure         :: hash         => coord_hash
    end implements Coord

contains

    integer function offset_factory_create(self, seed) result(val)
        OffsetFactory, intent(in) :: self
        integer, intent(in) :: seed
        val = seed + self%offset
    end function offset_factory_create

    integer function scale_factory_create(self, seed) result(val)
        ScaleFactory, intent(in) :: self
        integer, intent(in) :: seed
        val = seed * self%scale
    end function scale_factory_create

    subroutine di_register(self, name, factory)
        DIContainer, intent(inout) :: self
        class(character(len=:)), intent(in) :: name
        class(IFactory), intent(in) :: factory
        call self%factories%insert(name, factory)
    end subroutine di_register

    integer function di_resolve(self, name, seed) result(val)
        DIContainer, intent(in) :: self
        class(character(len=:)), intent(in) :: name
        integer, intent(in) :: seed
        class(IFactory) :: fact
        fact = self%factories%get(name)
        val = fact%create(seed)
    end function di_resolve

    subroutine di_try_resolve(self, name, seed, val, found)
        DIContainer, intent(in) :: self
        class(character(len=:)), intent(in) :: name
        integer, intent(in) :: seed
        integer, intent(out) :: val
        logical, intent(out) :: found
        class(IFactory) :: fact
        call self%factories%lookup(name, fact, found)
        if (found) then
            val = fact%create(seed)
        else
            val = -1
        end if
    end subroutine di_try_resolve

    logical function di_has(self, name) result(found)
        DIContainer, intent(in) :: self
        class(character(len=:)), intent(in) :: name
        found = self%factories%contains(name)
    end function di_has

    elemental function coord_eq(lhs, rhs) result(res)
        Coord, intent(in) :: lhs, rhs
        logical :: res
        res = (lhs%x == rhs%x .and. lhs%y == rhs%y)
    end function coord_eq

    subroutine coord_hash(self, state)
        Coord, intent(in) :: self
        Hasher, intent(inout) :: state
        call state%combine(self%x)
        call state%combine(self%y)
    end subroutine coord_hash

end module traits_containers_set_dict_01_m

program traits_containers_set_dict_01
    use containers, only: List, Set, Dictionary
    use traits_containers_set_dict_01_m
    implicit none

    call test_set_integer()
    call test_set_string()
    call test_dict_word_count()
    call test_dict_di_container()
    call test_custom_hashable_key()
    print *, "ok"

contains

    subroutine test_set_integer()
        Set{integer} :: s, t, u, inter, diff, copy_s
        integer, allocatable :: arr(:)
        integer :: i

        s = Set{integer}()
        if (.not. s%is_empty() .or. s%size() /= 0 .or. s%count() /= 0) error stop 101
        if (s%contains(10)) error stop 102

        s = Set([30, 10, 20, 10, 30])
        if (s%size() /= 3) error stop 103
        if (.not. s%contains(10) .or. .not. s%contains(20) .or. .not. s%contains(30)) error stop 104
        if (s%contains(40)) error stop 105

        ! Insertion order preserved
        arr = s%to_array()
        if (size(arr) /= 3) error stop 106
        if (any(arr /= [30, 10, 20])) error stop 107
        if (s%element_at(1) /= 30 .or. s%element_at(2) /= 10 .or. s%element_at(3) /= 20) error stop 108

        ! Remove and re-insert moves key to the end
        call s%remove(10)
        if (s%size() /= 2 .or. s%contains(10)) error stop 109
        if (s%element_at(1) /= 30 .or. s%element_at(2) /= 20) error stop 110
        call s%insert(10)
        if (s%size() /= 3) error stop 111
        if (s%element_at(1) /= 30 .or. s%element_at(2) /= 20 .or. s%element_at(3) /= 10) error stop 112

        ! Value semantics
        copy_s = s
        call copy_s%insert(99)
        if (s%contains(99) .or. .not. copy_s%contains(99)) error stop 113

        ! Set algebra
        t = Set([20, 40, 50])
        u = s%union(t)
        if (u%size() /= 5) error stop 114
        if (.not. s%is_subset_of(u) .or. .not. t%is_subset_of(u)) error stop 115
        if (u%is_subset_of(s)) error stop 116

        inter = s%intersection(t)
        if (inter%size() /= 1 .or. .not. inter%contains(20)) error stop 117

        diff = s%subtracting(t)
        if (diff%size() /= 2 .or. .not. diff%contains(30) .or. .not. diff%contains(10)) error stop 118

        ! Growth and compaction across many insertions and removals
        call s%clear()
        if (.not. s%is_empty()) error stop 119
        do i = 1, 40
            call s%insert(i)
        end do
        if (s%size() /= 40) error stop 120
        do i = 1, 40, 2
            call s%remove(i)
        end do
        if (s%size() /= 20) error stop 121
        do i = 41, 60
            call s%insert(i)
        end do
        if (s%size() /= 40) error stop 122
        do i = 2, 40, 2
            if (.not. s%contains(i)) error stop 123
        end do
        do i = 1, 39, 2
            if (s%contains(i)) error stop 124
        end do
        do i = 41, 60
            if (.not. s%contains(i)) error stop 125
        end do
    end subroutine test_set_integer

    subroutine test_set_string()
        Set{class(character(len=:))} :: a, b, u, inter
        class(character(len=:)), allocatable :: arr(:)

        a = Set([class(character(len=:)) :: "alpha", "beta", "alpha", "gamma"])
        if (a%size() /= 3) error stop 201
        if (.not. a%contains("beta") .or. a%contains("delta")) error stop 202

        arr = a%to_array()
        if (size(arr) /= 3) error stop 203
        if (arr(1) /= "alpha" .or. arr(2) /= "beta" .or. arr(3) /= "gamma") error stop 204

        call a%remove("beta")
        if (a%size() /= 2 .or. a%contains("beta")) error stop 205

        b = Set([class(character(len=:)) :: "gamma", "delta"])
        u = a%union(b)
        if (u%size() /= 3) error stop 206
        inter = a%intersection(b)
        if (inter%size() /= 1 .or. inter%element_at(1) /= "gamma") error stop 207
    end subroutine test_set_string

    subroutine test_dict_word_count()
        Dictionary{class(character(len=:)), integer} :: counts, copy_d, from_arr
        List{class(character(len=:))} :: ks
        List{integer} :: vs
        class(character(len=:)) :: words(7)
        integer :: i, v
        logical :: found

        words = [class(character(len=:)) :: &
            "to", "be", "or", "not", "to", "be", "to"]

        counts = Dictionary{class(character(len=:)), integer}()
        if (.not. counts%is_empty() .or. counts%size() /= 0) error stop 301

        do i = 1, size(words)
            call counts%insert(words(i), counts%get(words(i), default=0) + 1)
        end do

        if (counts%size() /= 4 .or. counts%count() /= 4) error stop 302
        if (counts%get("to") /= 3) error stop 303
        if (counts%get("be") /= 2) error stop 304
        if (counts%get("or") /= 1) error stop 305
        if (counts%get("not") /= 1) error stop 306
        if (counts%get("missing", default=-1) /= -1) error stop 307

        call counts%lookup("be", v, found)
        if (.not. found .or. v /= 2) error stop 308
        call counts%lookup("missing", v, found)
        if (found) error stop 309

        ! Insertion order & updating existing key keeps its position
        call counts%set("be", 20)
        if (counts%key_at(1) /= "to" .or. counts%value_at(1) /= 3) error stop 310
        if (counts%key_at(2) /= "be" .or. counts%value_at(2) /= 20) error stop 311
        if (counts%key_at(3) /= "or" .or. counts%value_at(3) /= 1) error stop 312
        if (counts%key_at(4) /= "not" .or. counts%value_at(4) /= 1) error stop 313

        ! keys() and values() return List{K} and List{V}
        ks = counts%keys()
        vs = counts%values()
        if (ks%size() /= 4 .or. vs%size() /= 4) error stop 314
        if (ks%item(2) /= "be" .or. vs%item(2) /= 20) error stop 315

        ! Remove and re-insert moves to end
        call counts%remove("be")
        if (counts%contains("be") .or. counts%size() /= 3) error stop 316
        call counts%insert("be", 200)
        if (counts%key_at(4) /= "be" .or. counts%value_at(4) /= 200) error stop 317

        ! Value semantics
        copy_d = counts
        call copy_d%set("to", 999)
        if (counts%get("to") /= 3 .or. copy_d%get("to") /= 999) error stop 318

        ! Dictionary(keys=..., values=...) initializer
        from_arr = Dictionary( &
            keys=[class(character(len=:)) :: "x", "yy", "zzz"], &
            values=[10, 20, 30])
        if (from_arr%size() /= 3) error stop 319
        if (from_arr%get("yy") /= 20) error stop 320

        call counts%clear()
        if (.not. counts%is_empty()) error stop 321
    end subroutine test_dict_word_count

    subroutine test_dict_di_container()
        DIContainer :: di
        integer :: val
        logical :: found

        call di%register("adder", OffsetFactory(100))
        call di%register("scaler", ScaleFactory(7))
        call di%register("shifter", OffsetFactory(-5))
        call di%register("f4", ScaleFactory(2))
        call di%register("f5", OffsetFactory(11))
        call di%register("f6", ScaleFactory(3))
        call di%register("f7", OffsetFactory(22))
        call di%register("f8", ScaleFactory(5))

        if (.not. di%has("adder") .or. di%has("unknown")) error stop 401
        if (di%resolve("adder", 23) /= 123) error stop 402
        if (di%resolve("scaler", 6) /= 42) error stop 403
        if (di%resolve("shifter", 12) /= 7) error stop 404
        if (di%resolve("f7", 8) /= 30) error stop 406
        if (di%resolve("f8", 4) /= 20) error stop 407

        ! Overwrite an existing factory with a different concrete type
        call di%register("adder", ScaleFactory(10))
        if (di%resolve("adder", 5) /= 50) error stop 405

        ! lookup with trait-object intent(out) value
        call di%try_resolve("adder", 7, val, found)
        if (.not. found .or. val /= 70) error stop 408
        call di%try_resolve("missing", 7, val, found)
        if (found .or. val /= -1) error stop 409
    end subroutine test_dict_di_container

    subroutine test_custom_hashable_key()
        Set{Coord} :: visited
        Dictionary{Coord, class(character(len=:))} :: labels
        Coord :: c1, c2, c3
        integer :: i

        c1 = Coord(1, 2)
        c2 = Coord(3, 4)
        c3 = Coord(1, 2)

        call visited%insert(c1)
        call visited%insert(c2)
        call visited%insert(c3)
        if (visited%size() /= 2) error stop 501
        if (.not. visited%contains(Coord(1, 2))) error stop 502
        if (visited%contains(Coord(5, 6))) error stop 503

        call labels%insert(c1, "origin-adjacent")
        call labels%insert(c2, "diagonal")
        if (labels%size() /= 2) error stop 504
        if (labels%get(c3) /= "origin-adjacent") error stop 505
        if (labels%get(Coord(9, 9), default="none") /= "none") error stop 506

        ! Stress growth with custom Hashable keys
        do i = 10, 40
            call labels%insert(Coord(i, i * 2), "pt")
        end do
        if (labels%size() /= 33) error stop 507
        if (labels%get(Coord(25, 50)) /= "pt") error stop 508
        if (labels%get(c2) /= "diagonal") error stop 509
    end subroutine test_custom_hashable_key

end program traits_containers_set_dict_01
