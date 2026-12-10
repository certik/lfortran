module traits_implements_character_01_m
    implicit none

    abstract interface :: IHashable
        function hash(self) result(h)
            type(itself), pass, intent(in) :: self
            integer(8) :: h
        end function
        elemental function operator(==)(lhs, rhs) result(res)
            type(itself), intent(in) :: lhs, rhs
            logical :: res
        end function operator(==)
    end interface IHashable

    abstract interface :: IComparable
        elemental function operator(<)(lhs, rhs) result(res)
            type(itself), intent(in) :: lhs, rhs
            logical :: res
        end function operator(<)
    end interface IComparable

    abstract interface :: ITag
        function tag(self) result(n)
            type(itself), pass, intent(in) :: self
            integer :: n
        end function
    end interface ITag

    abstract interface :: IDeferredTag
        function dtag(self) result(n)
            type(itself), pass, intent(in) :: self
            integer :: n
        end function
    end interface IDeferredTag

    abstract interface :: IEquatable
        elemental function operator(==)(lhs, rhs) result(res)
            type(itself), intent(in) :: lhs, rhs
            logical :: res
        end function operator(==)
    end interface IEquatable

    ! Length + kind wildcard conformance with method and intrinsic operator(==).
    implements IHashable :: character(kind=*, len=*)
        procedure :: hash => char_hash
    end implements character(kind=*, len=*)

    ! Length wildcard conformance with intrinsic operator(<).
    implements IComparable :: character(len=*)
    end implements character(*)

    ! Deferred-length spelling normalized to length wildcard.
    implements IDeferredTag :: character(len=:)
        procedure :: dtag => char_dtag
    end implements character(len=:)

    ! Distinct fixed-length conformances (including bare `character` -> len=1).
    implements ITag :: character
        procedure :: tag => tag_char1
    end implements character

    implements ITag :: character(len=5)
        procedure :: tag => tag_char5
    end implements character(len=5)

    implements ITag :: character(len=8)
        procedure :: tag => tag_char8
    end implements character(len=8)

    ! Numeric kind wildcard conformance with intrinsic operator(==).
    implements IEquatable :: integer(*)
    end implements integer(*)

    type, sealed :: KeyBox{IHashable :: K}
        type(K) :: key
    contains
        procedure, pass :: key_hash
        procedure, pass :: matches
    end type KeyBox

contains

    function char_hash(self) result(h)
        character(len=*), intent(in) :: self
        integer(8) :: h
        integer :: i, n
        n = len_trim(self)
        h = 1469598103934665603_8
        do i = 1, n
            h = ieor(h, int(iachar(self(i:i)), 8)) * 1099511628211_8
        end do
    end function char_hash

    function char_dtag(self) result(n)
        character(len=*), intent(in) :: self
        integer :: n
        n = len_trim(self)
    end function char_dtag

    function tag_char1(self) result(n)
        character(len=1), intent(in) :: self
        integer :: n
        n = iachar(self)
    end function tag_char1

    function tag_char5(self) result(n)
        character(len=5), intent(in) :: self
        integer :: n
        n = 500 + len_trim(self)
    end function tag_char5

    function tag_char8(self) result(n)
        character(len=8), intent(in) :: self
        integer :: n
        n = 800 + len_trim(self)
    end function tag_char8

    function key_hash(self) result(h)
        type(KeyBox{K}), intent(in) :: self
        integer(8) :: h
        h = self%key%hash()
    end function key_hash

    function matches(self, other) result(res)
        type(KeyBox{K}), intent(in) :: self
        type(K), intent(in) :: other
        logical :: res
        res = (self%key == other)
    end function matches

    function generic_hash{IHashable :: K}(x) result(h)
        type(K), intent(in) :: x
        integer(8) :: h
        h = x%hash()
    end function generic_hash

    function generic_less{IComparable :: K}(a, b) result(res)
        type(K), intent(in) :: a, b
        logical :: res
        res = (a < b)
    end function generic_less

    function generic_same{IEquatable :: T}(a, b) result(res)
        type(T), intent(in) :: a, b
        logical :: res
        res = (a == b)
    end function generic_same

end module traits_implements_character_01_m

program traits_implements_character_01
    use traits_implements_character_01_m
    implicit none

    character :: c1
    character(len=5) :: s5
    character(len=8) :: s8
    character(len=:), allocatable :: sd
    type(KeyBox{character(len=5)}) :: kb5
    type(KeyBox{character(len=8)}) :: kb8

    c1 = "A"
    s5 = "abc  "
    s8 = "abc"
    sd = "abc"

    ! Direct calls via character(kind=*, len=*) and character(len=:)
    if (s5%hash() /= s8%hash()) error stop 1
    if (s5%hash() /= sd%hash()) error stop 2
    if (s5%dtag() /= 3) error stop 3
    if (sd%dtag() /= 3) error stop 4

    ! Distinct fixed-length conformances
    if (c1%tag() /= iachar("A")) error stop 5
    if (s5%tag() /= 503) error stop 6
    if (s8%tag() /= 803) error stop 7

    ! Generic functions constrained by character traits
    if (generic_hash(s5) /= s5%hash()) error stop 8
    if (generic_hash(s8) /= s8%hash()) error stop 9
    if (.not. generic_less("apple", "zebra")) error stop 10
    if (generic_less("zebra", "apple")) error stop 11

    ! Generic derived types instantiated with character types
    kb5 = KeyBox{character(len=5)}("abc  ")
    kb8 = KeyBox{character(len=8)}("abc     ")
    if (kb5%key_hash() /= kb8%key_hash()) error stop 12
    if (.not. kb5%matches("abc  ")) error stop 13
    if (kb5%matches("abd  ")) error stop 14
    if (.not. kb8%matches("abc     ")) error stop 15

    ! Numeric kind wildcard conformance
    if (.not. generic_same(42_4, 42_4)) error stop 16
    if (.not. generic_same(42_8, 42_8)) error stop 17
    if (generic_same(1_2, 2_2)) error stop 18
end program traits_implements_character_01
