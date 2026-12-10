module traits_c3_cross_unit_02_mod_a
    use containers, only: List, Dictionary
    implicit none

    type, sealed :: Bag
        List{integer} :: items
    end type Bag
contains
    function make_list_a() result(xs)
        List{integer} :: xs
        call xs%append(10)
        call xs%append(20)
    end function make_list_a

    function make_dict_a() result(d)
        Dictionary{class(character(len=:)), integer} :: d
        call d%set("alpha", 1)
        call d%set("beta", 2)
    end function make_dict_a

    function make_bag_a() result(res)
        type(Bag) :: res
        call res%items%append(100)
        call res%items%append(200)
    end function make_bag_a
end module traits_c3_cross_unit_02_mod_a
