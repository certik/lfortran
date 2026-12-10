! The intrinsic module `containers` (`use, intrinsic :: containers`):
! generic value-semantic collections `List{U}`, `Set{Hashable :: E}`,
! `Dictionary{Hashable :: K, V}`, and free generic procedures `index_of`
! and `sort`.
module lfortran_intrinsic_containers
    use, intrinsic :: iso_fortran_env, only: int64
    use, intrinsic :: generics, only: Hasher, Equatable, Hashable, Comparable
    implicit none
    private
    public :: List, Set, Dictionary, index_of, sort

    type, public, sealed :: List{U}
        private
        U, allocatable :: elems(:)
        integer :: n = 0
    contains
        initial   :: list_empty, list_from_array
        procedure :: size        => list_size
        procedure :: count       => list_size
        procedure :: is_empty    => list_is_empty
        procedure :: capacity    => list_capacity
        procedure :: reserve     => list_reserve
        procedure :: append      => list_append
        procedure :: append_all  => list_append_all
        procedure :: item        => list_item
        procedure :: set_item    => list_set_item
        procedure :: first       => list_first
        procedure :: last        => list_last
        procedure :: insert      => list_insert
        procedure :: remove_at   => list_remove_at
        procedure :: remove      => list_remove_at
        procedure :: remove_last => list_remove_last
        procedure :: pop         => list_pop
        procedure :: clear       => list_clear
        procedure :: to_array    => list_to_array
    end type List

    implements :: List{U} with Equatable :: U
        procedure :: contains => list_contains
        procedure :: index_of => list_index_of
    end implements List

    implements :: List{U} with Comparable :: U
        procedure :: sort => list_sort
    end implements List

    implements Equatable :: List{U} with Equatable :: U
        procedure, static :: operator(==) => list_eq
    end implements List

    implements Hashable :: List{U} with Hashable :: U
        procedure, static :: operator(==) => list_eq
        procedure         :: hash         => list_hash
    end implements List

    type, public, sealed :: Set{Hashable :: E}
        private
        E, allocatable       :: elems(:)
        logical, allocatable :: live(:)
        integer, allocatable :: index(:)
        integer :: used = 0, n = 0
    contains
        initial   :: set_empty, set_from_array
        procedure :: size         => set_size
        procedure :: count        => set_size
        procedure :: is_empty     => set_is_empty
        procedure :: contains     => set_contains
        procedure :: insert       => set_insert
        procedure :: remove       => set_remove
        procedure :: clear        => set_clear
        procedure :: element_at   => set_element_at
        procedure :: to_array     => set_to_array
        procedure :: union        => set_union
        procedure :: intersection => set_intersection
        procedure :: subtracting  => set_subtracting
        procedure :: is_subset_of => set_is_subset_of
    end type Set

    implements Hashable :: Set{Hashable :: E}
        procedure, static :: operator(==) => set_eq
        procedure         :: hash         => set_hash
    end implements Set

    type, public, sealed :: Dictionary{Hashable :: K, V}
        private
        K, allocatable       :: ekeys(:)
        V, allocatable       :: evals(:)
        logical, allocatable :: live(:)
        integer, allocatable :: index(:)
        integer :: used = 0, n = 0
    contains
        initial   :: dict_empty, dict_from_arrays
        procedure :: size     => dict_size
        procedure :: count    => dict_size
        procedure :: is_empty => dict_is_empty
        procedure :: contains => dict_contains
        procedure :: insert   => dict_insert
        procedure :: set      => dict_insert
        procedure :: get      => dict_get
        procedure :: lookup   => dict_lookup
        procedure :: remove   => dict_remove
        procedure :: clear    => dict_clear
        procedure :: keys     => dict_keys
        procedure :: values   => dict_values
        procedure :: key_at   => dict_key_at
        procedure :: value_at => dict_value_at
    end type Dictionary

    implements Equatable :: Dictionary{Hashable :: K, V} with Equatable :: V
        procedure, static :: operator(==) => dict_eq
    end implements Dictionary

    implements Hashable :: Dictionary{Hashable :: K, V} with Hashable :: V
        procedure, static :: operator(==) => dict_eq
        procedure         :: hash         => dict_hash
    end implements Dictionary

contains

    ! =========================================================================
    ! List{U}
    ! =========================================================================

    function list_empty() result(self)
        List{U} :: self
        self%n = 0
    end function list_empty

    function list_from_array(xs) result(self)
        U, intent(in) :: xs(:)
        List{U}       :: self
        integer       :: i, m
        m = size(xs)
        if (m > 0) then
            call self%reserve(m)
            do i = 1, m
                self%elems(i) = xs(i)
            end do
            self%n = m
        end if
    end function list_from_array

    integer function list_size(self) result(res)
        List{U}, intent(in) :: self
        res = self%n
    end function list_size

    logical function list_is_empty(self) result(res)
        List{U}, intent(in) :: self
        res = (self%n == 0)
    end function list_is_empty

    integer function list_capacity(self) result(res)
        List{U}, intent(in) :: self
        if (allocated(self%elems)) then
            res = size(self%elems)
        else
            res = 0
        end if
    end function list_capacity

    subroutine list_reserve(self, cap)
        List{U}, intent(inout) :: self
        integer, intent(in)    :: cap
        U, allocatable :: tmp(:)
        integer :: i, new_cap
        if (self%capacity() >= cap) return
        new_cap = max(cap, 4)
        allocate(tmp(new_cap))
        do i = 1, self%n
            tmp(i) = self%elems(i)
        end do
        call move_alloc(tmp, self%elems)
    end subroutine list_reserve

    subroutine list_append(self, x)
        List{U}, intent(inout) :: self
        U,       intent(in)    :: x
        if (self%n == self%capacity()) then
            call self%reserve(max(2 * self%n, 4))
        end if
        self%n = self%n + 1
        self%elems(self%n) = x
    end subroutine list_append

    subroutine list_append_all(self, other)
        List{U}, intent(inout) :: self
        List{U}, intent(in)    :: other
        integer :: i
        if (other%n == 0) return
        call self%reserve(self%n + other%n)
        do i = 1, other%n
            self%n = self%n + 1
            self%elems(self%n) = other%elems(i)
        end do
    end subroutine list_append_all

    function list_item(self, i) result(x)
        List{U}, intent(in) :: self
        integer, intent(in) :: i
        U                   :: x
        if (i < 1 .or. i > self%n) error stop "List: index out of range"
        x = self%elems(i)
    end function list_item

    subroutine list_set_item(self, i, x)
        List{U}, intent(inout) :: self
        integer, intent(in)    :: i
        U,       intent(in)    :: x
        if (i < 1 .or. i > self%n) error stop "List: index out of range"
        self%elems(i) = x
    end subroutine list_set_item

    function list_first(self) result(x)
        List{U}, intent(in) :: self
        U                   :: x
        if (self%n == 0) error stop "List: empty list"
        x = self%elems(1)
    end function list_first

    function list_last(self) result(x)
        List{U}, intent(in) :: self
        U                   :: x
        if (self%n == 0) error stop "List: empty list"
        x = self%elems(self%n)
    end function list_last

    subroutine list_insert(self, x, i)
        List{U}, intent(inout) :: self
        U,       intent(in)    :: x
        integer, intent(in)    :: i
        integer :: j
        if (i < 1 .or. i > self%n + 1) error stop "List: index out of range"
        if (self%n == self%capacity()) then
            call self%reserve(max(2 * self%n, 4))
        end if
        do j = self%n, i, -1
            self%elems(j + 1) = self%elems(j)
        end do
        self%elems(i) = x
        self%n = self%n + 1
    end subroutine list_insert

    subroutine list_remove_at(self, i)
        List{U}, intent(inout) :: self
        integer, intent(in)    :: i
        integer :: j
        if (i < 1 .or. i > self%n) error stop "List: index out of range"
        do j = i, self%n - 1
            self%elems(j) = self%elems(j + 1)
        end do
        self%n = self%n - 1
    end subroutine list_remove_at

    subroutine list_remove_last(self)
        List{U}, intent(inout) :: self
        if (self%n == 0) error stop "List: empty list"
        self%n = self%n - 1
    end subroutine list_remove_last

    function list_pop(self) result(x)
        List{U}, intent(inout) :: self
        U                      :: x
        if (self%n == 0) error stop "List: empty list"
        x = self%elems(self%n)
        self%n = self%n - 1
    end function list_pop

    subroutine list_clear(self)
        List{U}, intent(inout) :: self
        if (allocated(self%elems)) deallocate(self%elems)
        self%n = 0
    end subroutine list_clear

    function list_to_array(self) result(res)
        List{U}, intent(in) :: self
        U, allocatable      :: res(:)
        integer             :: i
        allocate(res(self%n))
        do i = 1, self%n
            res(i) = self%elems(i)
        end do
    end function list_to_array

    logical function list_contains(self, val) result(res)
        List{U}, intent(in) :: self
        U,       intent(in) :: val
        integer :: i
        res = .false.
        do i = 1, self%n
            if (self%elems(i) == val) then
                res = .true.
                return
            end if
        end do
    end function list_contains

    integer function list_index_of(self, val) result(idx)
        List{U}, intent(in) :: self
        U,       intent(in) :: val
        integer :: i
        idx = 0
        do i = 1, self%n
            if (self%elems(i) == val) then
                idx = i
                return
            end if
        end do
    end function list_index_of

    subroutine list_sort(self)
        List{U}, intent(inout) :: self
        U       :: tmp
        integer :: n, start, end_idx, root, child
        n = self%n
        if (n <= 1) return
        do start = n / 2, 1, -1
            root = start
            do
                child = 2 * root
                if (child > n) exit
                if (child + 1 <= n) then
                    if (self%elems(child) < self%elems(child + 1)) child = child + 1
                end if
                if (self%elems(root) < self%elems(child)) then
                    tmp = self%elems(root)
                    self%elems(root) = self%elems(child)
                    self%elems(child) = tmp
                    root = child
                else
                    exit
                end if
            end do
        end do
        do end_idx = n, 2, -1
            tmp = self%elems(1)
            self%elems(1) = self%elems(end_idx)
            self%elems(end_idx) = tmp
            root = 1
            do
                child = 2 * root
                if (child > end_idx - 1) exit
                if (child + 1 <= end_idx - 1) then
                    if (self%elems(child) < self%elems(child + 1)) child = child + 1
                end if
                if (self%elems(root) < self%elems(child)) then
                    tmp = self%elems(root)
                    self%elems(root) = self%elems(child)
                    self%elems(child) = tmp
                    root = child
                else
                    exit
                end if
            end do
        end do
    end subroutine list_sort

    elemental function list_eq(lhs, rhs) result(res)
        List{U}, intent(in) :: lhs, rhs
        logical             :: res
        integer             :: i
        if (lhs%n /= rhs%n) then
            res = .false.
            return
        end if
        res = .true.
        do i = 1, lhs%n
            if (.not. (lhs%elems(i) == rhs%elems(i))) then
                res = .false.
                return
            end if
        end do
    end function list_eq

    subroutine list_hash(self, state)
        List{U}, intent(in)    :: self
        Hasher,  intent(inout) :: state
        integer :: i
        call state%combine(self%n)
        do i = 1, self%n
            call self%elems(i)%hash(state)
        end do
    end subroutine list_hash

    ! =========================================================================
    ! Set{Hashable :: E}
    ! =========================================================================

    function set_empty() result(self)
        Set{E} :: self
        self%used = 0
        self%n = 0
    end function set_empty

    function set_from_array(xs) result(self)
        E, intent(in) :: xs(:)
        Set{E}        :: self
        integer       :: i
        do i = 1, size(xs)
            call self%insert(xs(i))
        end do
    end function set_from_array

    integer function set_size(self) result(res)
        Set{E}, intent(in) :: self
        res = self%n
    end function set_size

    logical function set_is_empty(self) result(res)
        Set{E}, intent(in) :: self
        res = (self%n == 0)
    end function set_is_empty

    integer function set_find_slot(self, key) result(s)
        Set{E}, intent(in) :: self
        E,      intent(in) :: key
        Hasher  :: h
        integer :: mask, e, free
        call key%hash(h)
        mask = size(self%index) - 1
        s = int(iand(h%finalize(), int(mask, int64))) + 1
        free = 0
        do
            e = self%index(s)
            if (e == 0) then
                if (free /= 0) s = free
                return
            else if (e < 0) then
                if (free == 0) free = s
            else if (self%elems(e) == key) then
                return
            end if
            s = iand(s, mask) + 1
        end do
    end function set_find_slot

    subroutine set_make_room(self)
        Set{E}, intent(inout) :: self
        E, allocatable       :: new_elems(:)
        logical, allocatable :: new_live(:)
        integer, allocatable :: new_index(:)
        Hasher  :: h
        integer :: cap, new_cap, mask, i, pos, s
        if (.not. allocated(self%index)) then
            new_cap = 8
            allocate(self%elems(new_cap))
            allocate(self%live(new_cap))
            allocate(self%index(new_cap))
            self%live = .false.
            self%index = 0
            self%used = 0
            self%n = 0
            return
        end if
        cap = size(self%index)
        if (3 * (self%used + 1) < 2 * cap) return
        new_cap = cap
        do while (3 * (self%n + 1) >= 2 * new_cap)
            new_cap = new_cap * 2
        end do
        allocate(new_elems(new_cap))
        allocate(new_live(new_cap))
        allocate(new_index(new_cap))
        new_live = .false.
        new_index = 0
        mask = new_cap - 1
        pos = 0
        do i = 1, self%used
            if (self%live(i)) then
                pos = pos + 1
                new_elems(pos) = self%elems(i)
                new_live(pos) = .true.
                h = Hasher()
                call new_elems(pos)%hash(h)
                s = int(iand(h%finalize(), int(mask, int64))) + 1
                do while (new_index(s) /= 0)
                    s = iand(s, mask) + 1
                end do
                new_index(s) = pos
            end if
        end do
        call move_alloc(new_elems, self%elems)
        call move_alloc(new_live, self%live)
        call move_alloc(new_index, self%index)
        self%used = pos
    end subroutine set_make_room

    logical function set_contains(self, key) result(res)
        Set{E}, intent(in) :: self
        E,      intent(in) :: key
        integer :: s
        res = .false.
        if (self%n == 0) return
        s = set_find_slot(self, key)
        res = (self%index(s) > 0)
    end function set_contains

    subroutine set_insert(self, key)
        Set{E}, intent(inout) :: self
        E,      intent(in)    :: key
        integer :: s
        call set_make_room(self)
        s = set_find_slot(self, key)
        if (self%index(s) > 0) return
        self%used = self%used + 1
        self%n = self%n + 1
        self%elems(self%used) = key
        self%live(self%used) = .true.
        self%index(s) = self%used
    end subroutine set_insert

    subroutine set_remove(self, key)
        Set{E}, intent(inout) :: self
        E,      intent(in)    :: key
        integer :: s, e
        if (self%n == 0) return
        s = set_find_slot(self, key)
        e = self%index(s)
        if (e > 0) then
            self%live(e) = .false.
            self%index(s) = -1
            self%n = self%n - 1
        end if
    end subroutine set_remove

    subroutine set_clear(self)
        Set{E}, intent(inout) :: self
        if (allocated(self%elems)) deallocate(self%elems)
        if (allocated(self%live)) deallocate(self%live)
        if (allocated(self%index)) deallocate(self%index)
        self%used = 0
        self%n = 0
    end subroutine set_clear

    function set_element_at(self, i) result(x)
        Set{E},  intent(in) :: self
        integer, intent(in) :: i
        E                   :: x
        integer :: k, seen
        if (i < 1 .or. i > self%n) error stop "Set: index out of range"
        if (self%n == self%used) then
            x = self%elems(i)
            return
        end if
        seen = 0
        do k = 1, self%used
            if (self%live(k)) then
                seen = seen + 1
                if (seen == i) then
                    x = self%elems(k)
                    return
                end if
            end if
        end do
        error stop "Set: index out of range"
    end function set_element_at

    function set_to_array(self) result(res)
        Set{E}, intent(in) :: self
        E, allocatable     :: res(:)
        integer :: k, pos
        allocate(res(self%n))
        pos = 0
        do k = 1, self%used
            if (self%live(k)) then
                pos = pos + 1
                res(pos) = self%elems(k)
            end if
        end do
    end function set_to_array

    function set_union(self, other) result(res)
        Set{E}, intent(in) :: self, other
        Set{E}             :: res
        integer :: k
        do k = 1, self%used
            if (self%live(k)) call res%insert(self%elems(k))
        end do
        do k = 1, other%used
            if (other%live(k)) call res%insert(other%elems(k))
        end do
    end function set_union

    function set_intersection(self, other) result(res)
        Set{E}, intent(in) :: self, other
        Set{E}             :: res
        integer :: k
        do k = 1, self%used
            if (self%live(k)) then
                if (other%contains(self%elems(k))) call res%insert(self%elems(k))
            end if
        end do
    end function set_intersection

    function set_subtracting(self, other) result(res)
        Set{E}, intent(in) :: self, other
        Set{E}             :: res
        integer :: k
        do k = 1, self%used
            if (self%live(k)) then
                if (.not. other%contains(self%elems(k))) call res%insert(self%elems(k))
            end if
        end do
    end function set_subtracting

    logical function set_is_subset_of(self, other) result(res)
        Set{E}, intent(in) :: self, other
        integer :: k
        if (self%n > other%n) then
            res = .false.
            return
        end if
        res = .true.
        do k = 1, self%used
            if (self%live(k)) then
                if (.not. other%contains(self%elems(k))) then
                    res = .false.
                    return
                end if
            end if
        end do
    end function set_is_subset_of

    elemental function set_eq(lhs, rhs) result(res)
        Set{E}, intent(in) :: lhs, rhs
        logical            :: res
        logical            :: found
        integer            :: k, j
        if (lhs%n /= rhs%n) then
            res = .false.
            return
        end if
        res = .true.
        do k = 1, lhs%used
            if (lhs%live(k)) then
                found = .false.
                do j = 1, rhs%used
                    if (rhs%live(j)) then
                        if (lhs%elems(k) == rhs%elems(j)) then
                            found = .true.
                            exit
                        end if
                    end if
                end do
                if (.not. found) then
                    res = .false.
                    return
                end if
            end if
        end do
    end function set_eq

    subroutine set_hash(self, state)
        Set{E}, intent(in)    :: self
        Hasher, intent(inout) :: state
        Hasher         :: item_h
        integer(int64) :: acc
        integer        :: k
        acc = 0_int64
        do k = 1, self%used
            if (self%live(k)) then
                item_h = Hasher()
                call self%elems(k)%hash(item_h)
                acc = ieor(acc, item_h%finalize())
            end if
        end do
        call state%combine(self%n)
        call state%combine(acc)
    end subroutine set_hash

    ! =========================================================================
    ! Dictionary{Hashable :: K, V}
    ! =========================================================================

    function dict_empty() result(self)
        Dictionary{K, V} :: self
        self%used = 0
        self%n = 0
    end function dict_empty

    function dict_from_arrays(keys, values) result(self)
        K, intent(in)    :: keys(:)
        V, intent(in)    :: values(:)
        Dictionary{K, V} :: self
        integer          :: i
        if (size(keys) /= size(values)) then
            error stop "Dictionary: keys and values must have the same size"
        end if
        do i = 1, size(keys)
            call self%insert(keys(i), values(i))
        end do
    end function dict_from_arrays

    integer function dict_size(self) result(res)
        Dictionary{K, V}, intent(in) :: self
        res = self%n
    end function dict_size

    logical function dict_is_empty(self) result(res)
        Dictionary{K, V}, intent(in) :: self
        res = (self%n == 0)
    end function dict_is_empty

    integer function dict_find_slot(self, key) result(s)
        Dictionary{K, V}, intent(in) :: self
        K,                intent(in) :: key
        Hasher  :: h
        integer :: mask, e, free
        call key%hash(h)
        mask = size(self%index) - 1
        s = int(iand(h%finalize(), int(mask, int64))) + 1
        free = 0
        do
            e = self%index(s)
            if (e == 0) then
                if (free /= 0) s = free
                return
            else if (e < 0) then
                if (free == 0) free = s
            else if (self%ekeys(e) == key) then
                return
            end if
            s = iand(s, mask) + 1
        end do
    end function dict_find_slot

    subroutine dict_make_room(self)
        Dictionary{K, V}, intent(inout) :: self
        K,       allocatable :: new_keys(:)
        V,       allocatable :: new_vals(:)
        logical, allocatable :: new_live(:)
        integer, allocatable :: new_index(:)
        Hasher  :: h
        integer :: cap, new_cap, mask, i, pos, s
        if (.not. allocated(self%index)) then
            new_cap = 8
            allocate(self%ekeys(new_cap))
            allocate(self%evals(new_cap))
            allocate(self%live(new_cap))
            allocate(self%index(new_cap))
            self%live = .false.
            self%index = 0
            self%used = 0
            self%n = 0
            return
        end if
        cap = size(self%index)
        if (3 * (self%used + 1) < 2 * cap) return
        new_cap = cap
        do while (3 * (self%n + 1) >= 2 * new_cap)
            new_cap = new_cap * 2
        end do
        allocate(new_keys(new_cap))
        allocate(new_vals(new_cap))
        allocate(new_live(new_cap))
        allocate(new_index(new_cap))
        new_live = .false.
        new_index = 0
        mask = new_cap - 1
        pos = 0
        do i = 1, self%used
            if (self%live(i)) then
                pos = pos + 1
                new_keys(pos) = self%ekeys(i)
                new_vals(pos) = self%evals(i)
                new_live(pos) = .true.
                h = Hasher()
                call new_keys(pos)%hash(h)
                s = int(iand(h%finalize(), int(mask, int64))) + 1
                do while (new_index(s) /= 0)
                    s = iand(s, mask) + 1
                end do
                new_index(s) = pos
            end if
        end do
        call move_alloc(new_keys, self%ekeys)
        call move_alloc(new_vals, self%evals)
        call move_alloc(new_live, self%live)
        call move_alloc(new_index, self%index)
        self%used = pos
    end subroutine dict_make_room

    logical function dict_contains(self, key) result(res)
        Dictionary{K, V}, intent(in) :: self
        K,                intent(in) :: key
        integer :: s
        res = .false.
        if (self%n == 0) return
        s = dict_find_slot(self, key)
        res = (self%index(s) > 0)
    end function dict_contains

    subroutine dict_insert(self, key, val)
        Dictionary{K, V}, intent(inout) :: self
        K,                intent(in)    :: key
        V,                intent(in)    :: val
        integer :: s
        call dict_make_room(self)
        s = dict_find_slot(self, key)
        if (self%index(s) > 0) then
            self%evals(self%index(s)) = val
        else
            self%used = self%used + 1
            self%n = self%n + 1
            self%ekeys(self%used) = key
            self%evals(self%used) = val
            self%live(self%used) = .true.
            self%index(s) = self%used
        end if
    end subroutine dict_insert

    function dict_get(self, key, default) result(val)
        Dictionary{K, V}, intent(in) :: self
        K,                intent(in) :: key
        V, optional,      intent(in) :: default
        V                            :: val
        integer :: e
        e = 0
        if (self%n > 0) e = self%index(dict_find_slot(self, key))
        if (e > 0) then
            val = self%evals(e)
        else if (present(default)) then
            val = default
        else
            error stop "Dictionary: key not found"
        end if
    end function dict_get

    subroutine dict_lookup(self, key, val, found)
        Dictionary{K, V}, intent(in)  :: self
        K,                intent(in)  :: key
        V,                intent(out) :: val
        logical,          intent(out) :: found
        integer :: e
        e = 0
        if (self%n > 0) e = self%index(dict_find_slot(self, key))
        if (e > 0) then
            val = self%evals(e)
            found = .true.
        else
            found = .false.
        end if
    end subroutine dict_lookup

    subroutine dict_remove(self, key)
        Dictionary{K, V}, intent(inout) :: self
        K,                intent(in)    :: key
        integer :: s, e
        if (self%n == 0) return
        s = dict_find_slot(self, key)
        e = self%index(s)
        if (e > 0) then
            self%live(e) = .false.
            self%index(s) = -1
            self%n = self%n - 1
        end if
    end subroutine dict_remove

    subroutine dict_clear(self)
        Dictionary{K, V}, intent(inout) :: self
        if (allocated(self%ekeys)) deallocate(self%ekeys)
        if (allocated(self%evals)) deallocate(self%evals)
        if (allocated(self%live)) deallocate(self%live)
        if (allocated(self%index)) deallocate(self%index)
        self%used = 0
        self%n = 0
    end subroutine dict_clear

    function dict_keys(self) result(res)
        Dictionary{K, V}, intent(in) :: self
        List{K}                      :: res
        integer :: i
        if (self%n > 0) call res%reserve(self%n)
        do i = 1, self%used
            if (self%live(i)) call res%append(self%ekeys(i))
        end do
    end function dict_keys

    function dict_values(self) result(res)
        Dictionary{K, V}, intent(in) :: self
        List{V}                      :: res
        integer :: i
        if (self%n > 0) call res%reserve(self%n)
        do i = 1, self%used
            if (self%live(i)) call res%append(self%evals(i))
        end do
    end function dict_values

    function dict_key_at(self, i) result(key)
        Dictionary{K, V}, intent(in) :: self
        integer,          intent(in) :: i
        K                            :: key
        integer :: k, seen
        if (i < 1 .or. i > self%n) error stop "Dictionary: index out of range"
        if (self%n == self%used) then
            key = self%ekeys(i)
            return
        end if
        seen = 0
        do k = 1, self%used
            if (self%live(k)) then
                seen = seen + 1
                if (seen == i) then
                    key = self%ekeys(k)
                    return
                end if
            end if
        end do
        error stop "Dictionary: index out of range"
    end function dict_key_at

    function dict_value_at(self, i) result(val)
        Dictionary{K, V}, intent(in) :: self
        integer,          intent(in) :: i
        V                            :: val
        integer :: k, seen
        if (i < 1 .or. i > self%n) error stop "Dictionary: index out of range"
        if (self%n == self%used) then
            val = self%evals(i)
            return
        end if
        seen = 0
        do k = 1, self%used
            if (self%live(k)) then
                seen = seen + 1
                if (seen == i) then
                    val = self%evals(k)
                    return
                end if
            end if
        end do
        error stop "Dictionary: index out of range"
    end function dict_value_at

    elemental function dict_eq(lhs, rhs) result(res)
        Dictionary{K, V}, intent(in) :: lhs, rhs
        logical                      :: res
        logical                      :: found
        integer                      :: k, j
        if (lhs%n /= rhs%n) then
            res = .false.
            return
        end if
        res = .true.
        do k = 1, lhs%used
            if (lhs%live(k)) then
                found = .false.
                do j = 1, rhs%used
                    if (rhs%live(j)) then
                        if (lhs%ekeys(k) == rhs%ekeys(j)) then
                            if (lhs%evals(k) == rhs%evals(j)) found = .true.
                            exit
                        end if
                    end if
                end do
                if (.not. found) then
                    res = .false.
                    return
                end if
            end if
        end do
    end function dict_eq

    subroutine dict_hash(self, state)
        Dictionary{K, V}, intent(in)    :: self
        Hasher,           intent(inout) :: state
        Hasher         :: entry_h
        integer(int64) :: acc
        integer        :: k
        acc = 0_int64
        do k = 1, self%used
            if (self%live(k)) then
                entry_h = Hasher()
                call self%ekeys(k)%hash(entry_h)
                call self%evals(k)%hash(entry_h)
                acc = ieor(acc, entry_h%finalize())
            end if
        end do
        call state%combine(self%n)
        call state%combine(acc)
    end subroutine dict_hash

    ! =========================================================================
    ! Free generic procedures: index_of, sort
    ! =========================================================================

    integer function index_of{Equatable :: U}(xs, val) result(idx)
        List{U}, intent(in) :: xs
        U,       intent(in) :: val
        integer :: i
        idx = 0
        do i = 1, xs%n
            if (xs%elems(i) == val) then
                idx = i
                return
            end if
        end do
    end function index_of

    subroutine sort{Comparable :: U}(xs)
        List{U}, intent(inout) :: xs
        U       :: tmp
        integer :: n, start, end_idx, root, child
        n = xs%n
        if (n <= 1) return
        do start = n / 2, 1, -1
            root = start
            do
                child = 2 * root
                if (child > n) exit
                if (child + 1 <= n) then
                    if (xs%elems(child) < xs%elems(child + 1)) child = child + 1
                end if
                if (xs%elems(root) < xs%elems(child)) then
                    tmp = xs%elems(root)
                    xs%elems(root) = xs%elems(child)
                    xs%elems(child) = tmp
                    root = child
                else
                    exit
                end if
            end do
        end do
        do end_idx = n, 2, -1
            tmp = xs%elems(1)
            xs%elems(1) = xs%elems(end_idx)
            xs%elems(end_idx) = tmp
            root = 1
            do
                child = 2 * root
                if (child > end_idx - 1) exit
                if (child + 1 <= end_idx - 1) then
                    if (xs%elems(child) < xs%elems(child + 1)) child = child + 1
                end if
                if (xs%elems(root) < xs%elems(child)) then
                    tmp = xs%elems(root)
                    xs%elems(root) = xs%elems(child)
                    xs%elems(child) = tmp
                    root = child
                else
                    exit
                end if
            end do
        end do
    end subroutine sort

end module lfortran_intrinsic_containers
