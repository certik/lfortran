module traits_class_char_01_m
    use, intrinsic :: iso_fortran_env, only: int64
    use generics, only: Equatable, Hashable, Comparable, Hasher
    implicit none

    class(character(len=:)) :: mod_str

    type :: Person
        class(character(len=:)) :: name
        integer :: age = 0
    end type Person

    type :: SimpleList{Equatable :: T}
        type(T), allocatable :: items(:)
        integer :: n = 0
    contains
        procedure :: push => simple_list_push
        procedure :: contains => simple_list_contains
    end type SimpleList

contains

    subroutine simple_list_push(self, val)
        class(SimpleList{T}), intent(inout) :: self
        type(T), intent(in) :: val
        type(T), allocatable :: new_items(:)
        integer :: new_cap
        if (.not. allocated(self%items)) then
            allocate(self%items(2))
        else if (self%n == size(self%items)) then
            new_cap = size(self%items) * 2
            allocate(new_items(new_cap))
            new_items(1:self%n) = self%items(1:self%n)
            call move_alloc(new_items, self%items)
        end if
        self%n = self%n + 1
        self%items(self%n) = val
    end subroutine simple_list_push

    logical function simple_list_contains(self, target) result(found)
        class(SimpleList{T}), intent(in) :: self
        type(T), intent(in) :: target
        integer :: i
        found = .false.
        do i = 1, self%n
            if (self%items(i) == target) then
                found = .true.
                return
            end if
        end do
    end function simple_list_contains

    class(character(len=:)) function greet(who)
        class(character(len=:)), intent(in) :: who
        greet = "Hello, " // who // "!"
    end function greet

    function make_tag(prefix, body) result(res)
        class(character(len=:)), intent(in) :: prefix, body
        class(character(len=:)) :: res
        res = "[" // prefix // ":" // body // "]"
    end function make_tag

    subroutine check_in(s, expected, expected_len)
        class(character(len=:)), intent(in) :: s
        character(len=*), intent(in) :: expected
        integer, intent(in) :: expected_len
        if (len(s) /= expected_len) error stop 101
        if (s /= expected) error stop 102
    end subroutine check_in

    subroutine append_bang(s)
        class(character(len=:)), intent(inout) :: s
        s = s // "!"
    end subroutine append_bang

    subroutine set_out(s, val)
        class(character(len=:)), intent(out) :: s
        class(character(len=:)), intent(in) :: val
        s = val
    end subroutine set_out

    integer function total_len(arr) result(n)
        class(character(len=:)), intent(in) :: arr(:)
        integer :: i
        n = 0
        do i = 1, size(arr)
            if (allocated(arr(i))) n = n + len(arr(i))
        end do
    end function total_len

    logical function gen_eq{Equatable :: T}(a, b) result(res)
        type(T), intent(in) :: a, b
        res = (a == b)
    end function gen_eq

    logical function gen_lt{Comparable :: T}(a, b) result(res)
        type(T), intent(in) :: a, b
        res = (a < b)
    end function gen_lt

    integer(int64) function gen_hash{Hashable :: T}(x) result(res)
        type(T), intent(in) :: x
        type(Hasher) :: h
        call x%hash(h)
        res = h%finalize()
    end function gen_hash

end module traits_class_char_01_m

program traits_class_char_01
    use traits_class_char_01_m
    implicit none

    class(character(len=:)) :: s
    class(character(len=:, kind=1)) :: sk
    character(len=5) :: fixed5
    character(len=:), allocatable :: def_str
    type(Person) :: p
    class(character(len=:)) :: names(3), names2(3)
    class(character(len=:)), allocatable :: dyn(:)
    type(SimpleList{class(character(len=:))}) :: slist

    ! 1. Owning scalar local, kind=1, module var, component, function results
    if (allocated(s)) error stop 1
    s = "abc"
    if (.not. allocated(s)) error stop 2
    if (len(s) /= 3 .or. s /= "abc") error stop 3
    s = "much longer string"
    if (len(s) /= 18 .or. s /= "much longer string") error stop 4
    s = ""
    if (len(s) /= 0 .or. s /= "") error stop 5

    sk = "kind1"
    if (len(sk) /= 5 .or. sk /= "kind1") error stop 6

    mod_str = "module"
    if (len(mod_str) /= 6 .or. mod_str /= "module") error stop 7
    mod_str = "m"
    if (len(mod_str) /= 1 .or. mod_str /= "m") error stop 8

    p%name = "Ada"
    p%age = 36
    if (len(p%name) /= 3 .or. p%name /= "Ada") error stop 9
    p%name = "Ada Lovelace"
    if (len(p%name) /= 12 .or. p%name /= "Ada Lovelace") error stop 10

    s = greet("Fortran")
    if (len(s) /= 15 .or. s /= "Hello, Fortran!") error stop 11
    s = make_tag("k", "val")
    if (len(s) /= 7 .or. s /= "[k:val]") error stop 12

    ! 2. intent(in), intent(inout), intent(out) dummies
    fixed5 = "hi"
    def_str = "deferred"
    call check_in("literal", "literal", 7)
    call check_in("", "", 0)
    call check_in(fixed5, "hi   ", 5)
    call check_in(def_str, "deferred", 8)
    call check_in(p%name, "Ada Lovelace", 12)

    s = "go"
    call append_bang(s)
    if (len(s) /= 3 .or. s /= "go!") error stop 13
    call set_out(s, "replaced")
    if (len(s) /= 8 .or. s /= "replaced") error stop 14

    ! 3. Fixed-size heterogeneous class(character(len=:)) array
    if (allocated(names(1)) .or. allocated(names(2)) .or. allocated(names(3))) error stop 15
    names = [class(character(len=:)) :: "x", "Fortran", ""]
    if (.not. allocated(names(1))) error stop 16
    if (.not. allocated(names(2))) error stop 17
    if (.not. allocated(names(3))) error stop 18
    if (len(names(1)) /= 1 .or. names(1) /= "x") error stop 19
    if (len(names(2)) /= 7 .or. names(2) /= "Fortran") error stop 20
    if (len(names(3)) /= 0 .or. names(3) /= "") error stop 21
    if (total_len(names) /= 8) error stop 22

    names(1) = "Hello"
    names(2) = "ok"
    names(3) = "non-empty"
    if (len(names(1)) /= 5 .or. names(1) /= "Hello") error stop 23
    if (len(names(2)) /= 2 .or. names(2) /= "ok") error stop 24
    if (len(names(3)) /= 9 .or. names(3) /= "non-empty") error stop 25
    if (total_len(names) /= 16) error stop 26
    call check_in(names(3), "non-empty", 9)

    ! Passing array elements to intent(inout) and intent(out) dummies
    call append_bang(names(1))
    if (len(names(1)) /= 6 .or. names(1) /= "Hello!") error stop 58
    call set_out(names(2), "replaced_elem")
    if (len(names(2)) /= 13 .or. names(2) /= "replaced_elem") error stop 59
    names(1) = "Hello"
    names(2) = "ok"

    ! Whole-array deep copy: mutating names2 must not alias names
    names2 = names
    names2(1) = "Z"
    if (len(names2(1)) /= 1 .or. names2(1) /= "Z") error stop 51
    if (len(names(1)) /= 5 .or. names(1) /= "Hello") error stop 52
    if (len(names2(3)) /= 9 .or. names2(3) /= "non-empty") error stop 53

    ! Scalar broadcast assignment to existential string array
    names2 = "same"
    if (len(names2(1)) /= 4 .or. names2(1) /= "same") error stop 60
    if (len(names2(2)) /= 4 .or. names2(2) /= "same") error stop 61
    if (len(names2(3)) /= 4 .or. names2(3) /= "same") error stop 62
    names2(2) = "changed"
    if (len(names2(1)) /= 4 .or. names2(1) /= "same") error stop 63
    if (len(names2(2)) /= 7 .or. names2(2) /= "changed") error stop 64

    ! 4. Allocatable heterogeneous class(character(len=:)) array
    allocate(dyn(4))
    if (allocated(dyn(1)) .or. allocated(dyn(2)) .or. &
        allocated(dyn(3)) .or. allocated(dyn(4))) error stop 27
    dyn(1) = "a"
    dyn(2) = "longer"
    dyn(4) = ""
    if (.not. allocated(dyn(1))) error stop 28
    if (.not. allocated(dyn(2))) error stop 29
    if (allocated(dyn(3))) error stop 30
    if (.not. allocated(dyn(4))) error stop 31
    if (len(dyn(1)) /= 1 .or. len(dyn(2)) /= 6 .or. len(dyn(4)) /= 0) error stop 32
    if (total_len(dyn) /= 7) error stop 33

    dyn(2) = "z"
    if (len(dyn(2)) /= 1 .or. dyn(2) /= "z") error stop 34
    deallocate(dyn)
    allocate(dyn(3))
    dyn = [class(character(len=:)) :: "aa", "bbbbbb", "ccc"]
    if (size(dyn) /= 3) error stop 35
    if (len(dyn(1)) /= 2 .or. len(dyn(2)) /= 6 .or. len(dyn(3)) /= 3) error stop 36
    if (dyn(1) /= "aa" .or. dyn(2) /= "bbbbbb" .or. dyn(3) /= "ccc") error stop 37
    deallocate(dyn)

    ! 5. Generics (Equatable, Hashable, Comparable) with deferred & existential strings
    def_str = "apple"
    s = "apple"
    if (.not. gen_eq(def_str, s)) error stop 38
    if (.not. gen_eq(def_str, "apple")) error stop 39
    if (.not. gen_lt(def_str, "banana")) error stop 40
    if (gen_hash(def_str) /= gen_hash(s)) error stop 41
    if (gen_hash(def_str) /= gen_hash("apple")) error stop 42
    if (gen_hash(names(1)) /= gen_hash("Hello")) error stop 43

    ! 6. Generic derived type instantiated with class(character(len=:)) (with growth + move_alloc)
    call slist%push("a")
    call slist%push("hello world")
    call slist%push("")
    call slist%push("fourth")
    call slist%push("fifth element")
    if (slist%n /= 5) error stop 44
    if (len(slist%items(1)) /= 1 .or. slist%items(1) /= "a") error stop 45
    if (len(slist%items(2)) /= 11 .or. slist%items(2) /= "hello world") error stop 46
    if (len(slist%items(3)) /= 0 .or. slist%items(3) /= "") error stop 47
    if (len(slist%items(4)) /= 6 .or. slist%items(4) /= "fourth") error stop 54
    if (len(slist%items(5)) /= 13 .or. slist%items(5) /= "fifth element") error stop 55
    if (.not. slist%contains("hello world")) error stop 48
    if (.not. slist%contains("")) error stop 49
    if (.not. slist%contains("fifth element")) error stop 56
    if (slist%contains("missing")) error stop 50

    ! 7. type_name of string existential
    if (type_name{class(character(len=:))}() /= "class(character(len=:))") error stop 57

    print *, "PASS"
end program traits_class_char_01
