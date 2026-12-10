module traits_owning_scalar_01_m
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
        integer :: side
    contains
        procedure :: area => sq_area
        procedure :: scale => sq_scale
        procedure :: label_id => sq_label_id
        final :: sq_final
    end type

    type, implements(IShape + ILabel) :: Rect
        integer :: w, h
    contains
        procedure :: area => rect_area
        procedure :: scale => rect_scale
        procedure :: label_id => rect_label_id
        final :: rect_final
    end type

    type :: Holder
        class(IShape) :: item
    end type

    class(IShape) :: module_shape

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

    ! Non-owning class(IShape), intent(in) dummy
    function read_area(s) result(r)
        class(IShape), intent(in) :: s
        integer :: r
        r = s%area()
    end function

    ! Non-owning class(IShape), intent(inout) dummy
    subroutine double_shape(s)
        class(IShape), intent(inout) :: s
        call s%scale(2)
    end subroutine

    ! Owning class(IShape), allocatable, intent(inout) dummy
    subroutine replace_with_square(s, side)
        class(IShape), allocatable, intent(inout) :: s
        integer, intent(in) :: side
        s = Square(side)
    end subroutine

    ! Function result declared with result(res) without allocatable
    function make_shape(use_square, a, b) result(res)
        logical, intent(in) :: use_square
        integer, intent(in) :: a, b
        class(IShape) :: res
        if (use_square) then
            res = Square(a)
        else
            res = Rect(a, b)
        end if
    end function

    ! Function result declared in prefix without allocatable
    class(IShape) function make_shape_prefix(n)
        integer, intent(in) :: n
        make_shape_prefix = Square(n)
    end function

    ! Trait combination function result without allocatable
    class(IShape + ILabel) function make_combo(use_square, a, b)
        logical, intent(in) :: use_square
        integer, intent(in) :: a, b
        if (use_square) then
            make_combo = Square(a)
        else
            make_combo = Rect(a, b)
        end if
    end function

    ! Generic procedure with trait parameter P and owning local class(P)
    subroutine roundtrip_generic{AnyTrait :: P}(src, dst)
        class(P), intent(in) :: src
        class(P), allocatable, intent(out) :: dst
        class(P) :: tmp
        if (allocated(tmp)) error stop 90
        tmp = src
        if (.not. allocated(tmp)) error stop 91
        dst = tmp
    end subroutine

    subroutine test_locals_and_finalization()
        class(IShape) :: s, copy_s
        integer :: sq_before, rect_before

        if (allocated(s)) error stop 1
        if (allocated(copy_s)) error stop 2

        sq_before = finalized_squares
        rect_before = finalized_rects

        s = Square(3)
        if (.not. allocated(s)) error stop 3
        if (s%area() /= 9) error stop 4
        if (read_area(s) /= 9) error stop 5

        ! Mutate through non-owning intent(inout) dummy
        call double_shape(s)
        if (s%area() /= 36) error stop 6

        ! Copy owning local (value semantics)
        copy_s = s
        if (.not. allocated(copy_s)) error stop 7
        if (copy_s%area() /= 36) error stop 8

        ! Overwrite s with a different concrete type -> finalizes old Square
        sq_before = finalized_squares
        s = Rect(4, 5)
        if (finalized_squares /= sq_before + 1) error stop 9
        if (s%area() /= 20) error stop 10
        ! copy_s is unaffected
        if (copy_s%area() /= 36) error stop 11

        ! Pass owning local to allocatable intent(inout) dummy
        rect_before = finalized_rects
        call replace_with_square(s, 7)
        if (finalized_rects /= rect_before + 1) error stop 12
        if (s%area() /= 49) error stop 13

        ! Explicit deallocate
        sq_before = finalized_squares
        deallocate(s)
        if (allocated(s)) error stop 14
        if (finalized_squares /= sq_before + 1) error stop 15

        ! copy_s (Square) will be finalized on scope exit
    end subroutine

    subroutine test_components_and_finalization()
        type(Holder) :: h1, h2
        integer :: sq_before, rect_before

        if (allocated(h1%item)) error stop 20

        h1 = Holder(Square(5))
        if (.not. allocated(h1%item)) error stop 21
        if (h1%item%area() /= 25) error stop 22
        if (read_area(h1%item) /= 25) error stop 23

        ! Copy Holder (deep copy of owning component)
        h2 = h1
        if (.not. allocated(h2%item)) error stop 24
        if (h2%item%area() /= 25) error stop 25

        ! Overwrite component with different concrete type -> finalizes old Square
        sq_before = finalized_squares
        h1%item = Rect(3, 7)
        if (finalized_squares /= sq_before + 1) error stop 26
        if (h1%item%area() /= 21) error stop 27
        ! h2%item is unaffected
        if (h2%item%area() /= 25) error stop 28

        ! Mutate component through non-owning intent(inout) dummy
        call double_shape(h1%item)
        if (h1%item%area() /= 84) error stop 29

        ! Overwrite Rect component with Square -> finalizes old Rect
        rect_before = finalized_rects
        h1%item = Square(2)
        if (finalized_rects /= rect_before + 1) error stop 30
        if (h1%item%area() /= 4) error stop 31

        ! h1%item (Square) and h2%item (Square) finalized on scope exit
    end subroutine

    subroutine test_functions_and_combos()
        class(IShape) :: s
        class(IShape + ILabel) :: combo

        s = make_shape(.true., 6, 0)
        if (s%area() /= 36) error stop 40
        s = make_shape(.false., 3, 9)
        if (s%area() /= 27) error stop 41

        s = make_shape_prefix(7)
        if (s%area() /= 49) error stop 42

        if (allocated(combo)) error stop 43
        combo = make_combo(.true., 4, 0)
        if (.not. allocated(combo)) error stop 44
        if (combo%area() /= 16) error stop 45
        if (combo%label_id() /= 104) error stop 46

        combo = make_combo(.false., 2, 5)
        if (combo%area() /= 10) error stop 47
        if (combo%label_id() /= 207) error stop 48
    end subroutine

    subroutine test_generic_trait_param()
        class(IShape) :: src, dst
        src = Rect(5, 6)
        call roundtrip_generic{IShape}(src, dst)
        if (.not. allocated(dst)) error stop 50
        if (dst%area() /= 30) error stop 51
    end subroutine

end module

program traits_owning_scalar_01
    use traits_owning_scalar_01_m
    implicit none
    integer :: sq_before, rect_before

    sq_before = finalized_squares
    call test_locals_and_finalization()
    ! copy_s (Square) must have been finalized when test_locals_and_finalization exited
    if (finalized_squares <= sq_before) error stop 60

    sq_before = finalized_squares
    call test_components_and_finalization()
    ! h1%item and h2%item (both Squares) must have been finalized on scope exit
    if (finalized_squares < sq_before + 2) error stop 61

    call test_functions_and_combos()
    call test_generic_trait_param()

    ! Module-level owning class(IShape) variable
    if (allocated(module_shape)) error stop 70
    module_shape = Square(8)
    if (.not. allocated(module_shape)) error stop 71
    if (module_shape%area() /= 64) error stop 72
    if (read_area(module_shape) /= 64) error stop 73

    sq_before = finalized_squares
    module_shape = Rect(4, 9)
    if (finalized_squares /= sq_before + 1) error stop 74
    if (module_shape%area() /= 36) error stop 75

    rect_before = finalized_rects
    deallocate(module_shape)
    if (allocated(module_shape)) error stop 76
    if (finalized_rects /= rect_before + 1) error stop 77

    print '(a)', "ok"
end program
