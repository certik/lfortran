! The intrinsic module `generics` (`use, intrinsic :: generics`): predefined
! traits for the generics constraints of the traits proposal. `Numeric` is
! the closed type set of every integer, real and complex type of every kind
! that LFortran supports.
module lfortran_intrinsic_generics
implicit none
private
public :: Numeric

abstract interface :: Numeric
    integer(*) | real(*) | complex(*)
end interface Numeric

end module
