program traits_sealed_separate_01
    use traits_sealed_separate_01_client, only: SomeType
    use traits_sealed_separate_01_some_type, only: init_obj, my_procedure, get_total
    implicit none

    type(SomeType) :: s

    if (s%tag /= 7) error stop 1
    call init_obj(10)
    call my_procedure()
    if (get_total() /= 11) error stop 2
    call my_procedure()
    if (get_total() /= 12) error stop 3
end program traits_sealed_separate_01
