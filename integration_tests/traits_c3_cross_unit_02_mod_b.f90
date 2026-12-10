module traits_c3_cross_unit_02_mod_b
    use containers, only: List, Dictionary
    implicit none
contains
    subroutine append_list_b(xs, v)
        List{integer}, intent(inout) :: xs
        integer, intent(in) :: v
        call xs%append(v)
    end subroutine append_list_b

    subroutine add_dict_b(d, k, v)
        Dictionary{class(character(len=:)), integer}, intent(inout) :: d
        character(len=*), intent(in) :: k
        integer, intent(in) :: v
        call d%set(k, v)
    end subroutine add_dict_b
end module traits_c3_cross_unit_02_mod_b
