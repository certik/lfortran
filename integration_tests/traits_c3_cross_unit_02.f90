! C3 (TD-25) multi-file / separate-compilation test:
! Two separate modules and the main program all instantiate List{integer} and
! Dictionary{class(character(len=:)), integer}, testing canonical mangling,
! WeakODR/COMDAT link-time deduplication, and .mod round-tripping.
program traits_c3_cross_unit_02
    use containers, only: List, Dictionary
    use traits_c3_cross_unit_02_mod_a, only: Bag, make_list_a, make_dict_a, make_bag_a
    use traits_c3_cross_unit_02_mod_b, only: append_list_b, add_dict_b
    implicit none

    List{integer} :: xs
    Dictionary{class(character(len=:)), integer} :: d
    type(Bag) :: my_bag

    xs = make_list_a()
    call append_list_b(xs, 30)
    call xs%append(40)
    if (xs%size() /= 4) error stop 1
    if (xs%item(1) /= 10) error stop 2
    if (xs%item(2) /= 20) error stop 3
    if (xs%item(3) /= 30) error stop 4
    if (xs%item(4) /= 40) error stop 5

    d = make_dict_a()
    call add_dict_b(d, "gamma", 3)
    call d%set("delta", 4)
    if (d%size() /= 4) error stop 6
    if (d%get("alpha") /= 1) error stop 7
    if (d%get("beta") /= 2) error stop 8
    if (d%get("gamma") /= 3) error stop 9
    if (d%get("delta") /= 4) error stop 10

    my_bag = make_bag_a()
    call append_list_b(my_bag%items, 300)
    if (my_bag%items%size() /= 3) error stop 11
    if (my_bag%items%item(1) /= 100) error stop 12
    if (my_bag%items%item(2) /= 200) error stop 13
    if (my_bag%items%item(3) /= 300) error stop 14

    print *, "PASS"
end program traits_c3_cross_unit_02
