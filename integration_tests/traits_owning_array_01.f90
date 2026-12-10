! Stage 1.3 (C1 for arrays): heterogeneous owning class(P) arrays.
! Covers fixed-size 1-D & 2-D class(P) arrays, allocatable class(P) arrays
! allocated without a type-spec, uniform-to-element-wise conversion,
! [class(P) :: ...] array constructors, trait combinations, components,
! passing arrays and elements to dummies, allocated(a(i)), finalization on
! overwrite/deallocate/scope-exit, and zero memory leaks.
module traits_owning_array_01_m
    implicit none

    integer :: finalized_squares = 0
    integer :: finalized_rects = 0

    abstract interface :: IShape
        function area(self) result(r)
            type(itself), pass, intent(in) :: self
            integer :: r
        end function
        subroutine scale(self, factor)
            type(itself), pass, intent(inout) :: self
            integer, intent(in) :: factor
        end subroutine
    end interface

    abstract interface :: ILabel
        function label_id(self) result(id)
            type(itself), pass, intent(in) :: self
            integer :: id
        end function
    end interface

    type, implements(IShape + ILabel) :: Square
        integer :: side = 1
    contains
        procedure :: area => sq_area
        procedure :: scale => sq_scale
        procedure :: label_id => sq_label_id
        final :: sq_final
    end type

    type, implements(IShape + ILabel) :: Rect
        integer :: w = 1, h = 1
    contains
        procedure :: area => rect_area
        procedure :: scale => rect_scale
        procedure :: label_id => rect_label_id
        final :: rect_final
    end type

    type :: GridHolder
        class(IShape) :: bc(2, 2)
    end type

contains

    function sq_area(self) result(r)
        class(Square), intent(in) :: self
        integer :: r
        r = self%side * self%side
    end function

    subroutine sq_scale(self, factor)
        class(Square), intent(inout) :: self
        integer, intent(in) :: factor
        self%side = self%side * factor
    end subroutine

    function sq_label_id(self) result(id)
        class(Square), intent(in) :: self
        integer :: id
        id = 100 + self%side
    end function

    subroutine sq_final(self)
        type(Square), intent(inout) :: self
        finalized_squares = finalized_squares + 1
        self%side = -1
    end subroutine

    function rect_area(self) result(r)
        class(Rect), intent(in) :: self
        integer :: r
        r = self%w * self%h
    end function

    subroutine rect_scale(self, factor)
        class(Rect), intent(inout) :: self
        integer, intent(in) :: factor
        self%w = self%w * factor
        self%h = self%h * factor
    end subroutine

    function rect_label_id(self) result(id)
        class(Rect), intent(in) :: self
        integer :: id
        id = 200 + self%w + self%h
    end function

    subroutine rect_final(self)
        type(Rect), intent(inout) :: self
        finalized_rects = finalized_rects + 1
        self%w = -1
        self%h = -1
    end subroutine

    function read_area(s) result(r)
        class(IShape), intent(in) :: s
        integer :: r
        r = s%area()
    end function

    subroutine double_shape(s)
        class(IShape), intent(inout) :: s
        call s%scale(2)
    end subroutine

    function sum_areas(arr) result(total)
        class(IShape), intent(in) :: arr(:)
        integer :: total, i
        total = 0
        do i = 1, size(arr)
            if (allocated(arr(i))) then
                total = total + arr(i)%area()
            end if
        end do
    end function

    subroutine scale_all(arr, factor)
        class(IShape), intent(inout) :: arr(:)
        integer, intent(in) :: factor
        integer :: i
        do i = 1, size(arr)
            if (allocated(arr(i))) then
                call arr(i)%scale(factor)
            end if
        end do
    end subroutine

    function sum_areas_2d(mat) result(total)
        class(IShape), intent(in) :: mat(:, :)
        integer :: total, i, j
        total = 0
        do j = 1, size(mat, 2)
            do i = 1, size(mat, 1)
                if (allocated(mat(i, j))) then
                    total = total + mat(i, j)%area()
                end if
            end do
        end do
    end function

    subroutine test_fixed_1d_and_2d()
        class(IShape) :: a(3)
        class(IShape) :: bc(2, 3)
        integer :: i, j

        ! Initially all elements are unallocated
        do i = 1, 3
            if (allocated(a(i))) error stop 1
        end do
        do j = 1, 3
            do i = 1, 2
                if (allocated(bc(i, j))) error stop 2
            end do
        end do

        ! Assign heterogeneous concrete values
        a(1) = Square(3)      ! area = 9
        a(2) = Rect(2, 5)     ! area = 10
        a(3) = Square(4)      ! area = 16
        if (.not. allocated(a(1))) error stop 3
        if (.not. allocated(a(2))) error stop 4
        if (.not. allocated(a(3))) error stop 5
        if (a(1)%area() /= 9) error stop 6
        if (a(2)%area() /= 10) error stop 7
        if (a(3)%area() /= 16) error stop 8

        ! Pass element to scalar class(IShape) dummies
        if (read_area(a(1)) /= 9) error stop 9
        if (read_area(a(2)) /= 10) error stop 10
        call double_shape(a(1)) ! Square(6), area = 36
        if (a(1)%area() /= 36) error stop 11

        ! Pass fixed-size array to assumed-shape class(IShape) dummy
        if (sum_areas(a) /= 36 + 10 + 16) error stop 12

        ! Element-to-element copy and self-assignment
        a(3) = a(2)           ! Rect(2, 5), finalizes old Square(4)
        a(1) = a(1)           ! self-assignment, stays Square(6)
        if (a(3)%area() /= 10) error stop 13
        if (a(1)%area() /= 36) error stop 14

        ! Overwrite element with a different concrete type
        a(1) = Rect(4, 7)     ! area = 28, finalizes old Square(6)
        if (a(1)%area() /= 28) error stop 15
        if (sum_areas(a) /= 28 + 10 + 10) error stop 16

        ! 2-D fixed-size array with partially populated heterogeneous elements
        bc(1, 1) = Square(2)  ! 4
        bc(2, 1) = Rect(3, 4) ! 12
        bc(1, 3) = Square(5)  ! 25
        if (.not. allocated(bc(1, 1))) error stop 17
        if (allocated(bc(1, 2))) error stop 18
        if (allocated(bc(2, 2))) error stop 19
        if (allocated(bc(2, 3))) error stop 20
        if (sum_areas_2d(bc) /= 4 + 12 + 25) error stop 21
    end subroutine

    subroutine test_allocatable_and_conversion()
        class(IShape), allocatable :: a(:)
        class(IShape), allocatable :: u(:)
        integer :: sq_before, rect_before

        ! allocate(a(n)) without type-spec: elements start unallocated
        if (allocated(a)) error stop 30
        allocate(a(3))
        if (.not. allocated(a)) error stop 31
        if (size(a) /= 3) error stop 32
        if (allocated(a(1)) .or. allocated(a(2)) .or. allocated(a(3))) error stop 33

        a(1) = Square(5)      ! 25
        a(3) = Rect(3, 6)     ! 18
        if (.not. allocated(a(1))) error stop 34
        if (allocated(a(2))) error stop 35
        if (.not. allocated(a(3))) error stop 36
        if (sum_areas(a) /= 43) error stop 37

        call scale_all(a, 2)  ! Square(10)->100, Rect(6,12)->72
        if (a(1)%area() /= 100) error stop 38
        if (a(3)%area() /= 72) error stop 39

        sq_before = finalized_squares
        rect_before = finalized_rects
        deallocate(a)
        if (allocated(a)) error stop 40
        if (finalized_squares /= sq_before + 1) error stop 41
        if (finalized_rects /= rect_before + 1) error stop 42

        ! Uniform allocation, then type-changing assignment converts to element-wise
        allocate(Square :: u(3))
        if (.not. allocated(u(1))) error stop 43
        if (.not. allocated(u(2))) error stop 44
        u(1) = Square(2)      ! same type -> stays uniform
        u(2) = Square(3)
        u(3) = Square(4)
        if (sum_areas(u) /= 4 + 9 + 16) error stop 45

        sq_before = finalized_squares
        u(2) = Rect(5, 6)     ! different type -> converts to element-wise!
        if (finalized_squares /= sq_before + 1) error stop 46
        if (u(1)%area() /= 4) error stop 47
        if (u(2)%area() /= 30) error stop 48
        if (u(3)%area() /= 16) error stop 49
        if (sum_areas(u) /= 50) error stop 50

        deallocate(u)
    end subroutine

    subroutine test_array_constructors()
        class(IShape), allocatable :: a(:)
        class(IShape) :: fixed(2)
        type(Square) :: s1
        type(Rect) :: r1
        integer :: k

        s1 = Square(3)
        r1 = Rect(4, 5)

        ! Assign array constructor to allocatable class(IShape) array
        a = [class(IShape) :: s1, r1, Square(2)]
        if (.not. allocated(a)) error stop 60
        if (size(a) /= 3) error stop 61
        if (a(1)%area() /= 9) error stop 62
        if (a(2)%area() /= 20) error stop 63
        if (a(3)%area() /= 4) error stop 64
        if (sum_areas(a) /= 33) error stop 65

        ! Pass array constructor directly to assumed-shape dummy
        if (sum_areas([class(IShape) :: Square(5), Rect(2, 3)]) /= 31) error stop 66

        ! Assign array constructor to fixed-size class(IShape) array
        fixed = [class(IShape) :: Rect(2, 7), Square(6)]
        if (fixed(1)%area() /= 14) error stop 67
        if (fixed(2)%area() /= 36) error stop 68

        ! Array constructor inside a loop (checks no leak or double allocation)
        do k = 1, 3
            a = [class(IShape) :: Square(k), Rect(k, k + 1)]
            if (sum_areas(a) /= k * k + k * (k + 1)) error stop 69
        end do

        ! Empty array constructor
        a = [class(IShape) :: ]
        if (.not. allocated(a)) error stop 70
        if (size(a) /= 0) error stop 71
        if (sum_areas(a) /= 0) error stop 72
    end subroutine

    subroutine test_combination_and_component()
        class(IShape + ILabel) :: comb(2)
        type(GridHolder) :: g1, g2

        comb = [class(IShape + ILabel) :: Square(4), Rect(3, 5)]
        if (comb(1)%area() /= 16) error stop 80
        if (comb(1)%label_id() /= 104) error stop 81
        if (comb(2)%area() /= 15) error stop 82
        if (comb(2)%label_id() /= 208) error stop 83

        if (allocated(g1%bc(1, 1))) error stop 84
        g1%bc(1, 1) = Square(3)
        g1%bc(2, 2) = Rect(4, 5)
        g2 = g1
        g1%bc(1, 1) = Rect(1, 2)
        if (g1%bc(1, 1)%area() /= 2) error stop 85
        if (g2%bc(1, 1)%area() /= 9) error stop 86
        if (g2%bc(2, 2)%area() /= 20) error stop 87
    end subroutine

    subroutine test_runtime_size(n)
        integer, intent(in) :: n
        class(IShape) :: a(n)
        integer :: i
        do i = 1, n
            if (allocated(a(i))) error stop 88
            if (mod(i, 2) == 1) then
                a(i) = Square(i)
            else
                a(i) = Rect(i, i + 1)
            end if
        end do
        if (sum_areas(a) /= 1 + 6 + 9 + 20) error stop 89
    end subroutine

    subroutine test_strided_and_scalar_broadcast()
        class(IShape) :: src(5)
        class(IShape) :: mat(2, 3)
        class(IShape), allocatable :: sliced(:)
        class(IShape) :: rev(3)
        class(IShape) :: row(3)
        integer :: i

        src = [class(IShape) :: Square(1), Rect(2, 3), Square(3), Rect(4, 5), Square(5)]
        ! Strided section with step 2: elements 1, 3, 5 -> areas 1, 9, 25
        sliced = src(1:5:2)
        if (size(sliced) /= 3) error stop 93
        if (sliced(1)%area() /= 1) error stop 94
        if (sliced(2)%area() /= 9) error stop 95
        if (sliced(3)%area() /= 25) error stop 96

        ! Reverse strided section: elements 3, 2, 1 -> areas 9, 6, 1
        rev = src(3:1:-1)
        if (rev(1)%area() /= 9) error stop 97
        if (rev(2)%area() /= 6) error stop 98
        if (rev(3)%area() /= 1) error stop 99

        ! 2-D non-contiguous row slice: mat(1, :)
        mat(1, 1) = Square(2)   ! 4
        mat(2, 1) = Square(10)  ! 100
        mat(1, 2) = Rect(3, 5)  ! 15
        mat(2, 2) = Square(20)  ! 400
        mat(1, 3) = Square(6)   ! 36
        mat(2, 3) = Square(30)  ! 900
        row = mat(1, :)
        if (row(1)%area() /= 4) error stop 100
        if (row(2)%area() /= 15) error stop 101
        if (row(3)%area() /= 36) error stop 102

        ! Scalar broadcast onto an element-wise owning array
        sliced = Square(4)
        do i = 1, 3
            if (sliced(i)%area() /= 16) error stop 103
        end do
    end subroutine

    subroutine test_trait_param_array{AnyTrait :: P}(x, y, out_elem, out_u1, ok)
        class(P), intent(in) :: x, y
        class(P), allocatable, intent(out) :: out_elem, out_u1
        logical, intent(out) :: ok
        class(P), allocatable :: a(:), u(:)
        class(P) :: fixed(2)
        allocate(a(2))
        ok = (.not. allocated(a(1))) .and. (.not. allocated(a(2))) &
             .and. (.not. allocated(fixed(1))) .and. (.not. allocated(fixed(2)))
        a(1) = x
        a(2) = y
        fixed = [class(P) :: x, y]
        ok = ok .and. allocated(a(1)) .and. allocated(a(2)) &
                .and. allocated(fixed(1)) .and. allocated(fixed(2))
        ! Copy out an element from `fixed` so the caller dispatches a method on it
        ! (verifies full header size was preserved during whole-array copy).
        out_elem = fixed(2)
        ! Source-allocated erased trait-parameter array overwritten with another type
        allocate(u(2), source=x)
        u(2) = y
        out_u1 = u(1)
        deallocate(u)
        deallocate(a)
    end subroutine

end module

program traits_owning_array_01
    use traits_owning_array_01_m
    implicit none

    integer :: sq_before, rect_before
    logical :: ok
    class(IShape), allocatable :: copied_shape, copied_u1

    sq_before = finalized_squares
    rect_before = finalized_rects
    call test_fixed_1d_and_2d()
    ! test_fixed_1d_and_2d finalizes on overwrite + scope exit:
    ! a: Square(4) overwritten by a(2), Square(6) overwritten by Rect(4,7),
    !    scope exit frees Rect(4,7), Rect(2,5), Rect(2,5)
    ! bc: scope exit frees Square(2), Rect(3,4), Square(5)
    if (finalized_squares < sq_before + 4) error stop 90
    if (finalized_rects < rect_before + 4) error stop 91

    call test_allocatable_and_conversion()
    call test_array_constructors()
    sq_before = finalized_squares
    rect_before = finalized_rects
    call test_combination_and_component()
    if (finalized_squares < sq_before + 2) error stop 104
    if (finalized_rects < rect_before + 3) error stop 105
    call test_runtime_size(4)
    call test_strided_and_scalar_broadcast()
    call test_trait_param_array{IShape}(Square(2), Rect(3, 4), copied_shape, copied_u1, ok)
    if (.not. ok) error stop 92
    if (.not. allocated(copied_shape)) error stop 106
    if (copied_shape%area() /= 12) error stop 107
    if (.not. allocated(copied_u1)) error stop 108
    if (copied_u1%area() /= 4) error stop 109

    print *, "ok"
end program
