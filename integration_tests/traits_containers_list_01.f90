module traits_containers_list_01_m
    use generics, only: Equatable, Comparable
    use containers, only: List, index_of, sort
    implicit none

    abstract interface :: IObserver
        subroutine notify(self, event_id, sink)
            pass, intent(in) :: self
            integer, intent(in) :: event_id
            integer, intent(inout) :: sink
        end subroutine notify
    end interface IObserver

    type, sealed :: AddObserver
        integer :: delta = 0
    end type AddObserver

    implements IObserver :: AddObserver
        procedure :: notify => add_observer_notify
    end implements AddObserver

    type, sealed :: MulObserver
        integer :: factor = 1
    end type MulObserver

    implements IObserver :: MulObserver
        procedure :: notify => mul_observer_notify
    end implements MulObserver

    type, sealed :: Subject
        private
        List{class(IObserver)} :: observers
    contains
        procedure :: attach => subject_attach
        procedure :: count => subject_count
        procedure :: notify_all => subject_notify_all
    end type Subject

    ! 2-D boundary condition acceptance case (Sect. 4.5 / Stage 1.8)
    abstract interface :: IBCondition
        subroutine apply(self, u, side, dim_idx)
            pass, intent(in) :: self
            real, intent(inout) :: u
            integer, intent(in) :: side, dim_idx
        end subroutine apply
    end interface IBCondition

    type, sealed :: Dirichlet
        real :: val = 0.0
    end type Dirichlet

    implements IBCondition :: Dirichlet
        procedure :: apply => dirichlet_apply
    end implements Dirichlet

    type, sealed :: Neumann
        real :: slope = 0.0
    end type Neumann

    implements IBCondition :: Neumann
        procedure :: apply => neumann_apply
    end implements Neumann

    type, sealed :: Solver
        class(IBCondition) :: bc(2, 3)
    end type Solver

    ! Custom Comparable type for sort / index_of
    type, sealed :: Priority
        integer :: level = 0
        integer :: tag = 0
    end type Priority

    implements Comparable :: Priority
        procedure, static :: operator(==) => priority_eq
        procedure, static :: operator(<)  => priority_lt
    end implements Priority

contains

    subroutine add_observer_notify(self, event_id, sink)
        AddObserver, intent(in) :: self
        integer, intent(in) :: event_id
        integer, intent(inout) :: sink
        sink = sink + event_id + self%delta
    end subroutine add_observer_notify

    subroutine mul_observer_notify(self, event_id, sink)
        MulObserver, intent(in) :: self
        integer, intent(in) :: event_id
        integer, intent(inout) :: sink
        sink = sink + event_id * self%factor
    end subroutine mul_observer_notify

    subroutine subject_attach(self, obs)
        Subject, intent(inout) :: self
        class(IObserver), intent(in) :: obs
        call self%observers%append(obs)
    end subroutine subject_attach

    integer function subject_count(self) result(n)
        Subject, intent(in) :: self
        n = self%observers%size()
    end function subject_count

    subroutine subject_notify_all(self, event_id, sink)
        Subject, intent(in) :: self
        integer, intent(in) :: event_id
        integer, intent(inout) :: sink
        class(IObserver) :: obs
        integer :: i
        do i = 1, self%observers%size()
            obs = self%observers%item(i)
            call obs%notify(event_id, sink)
        end do
    end subroutine subject_notify_all

    subroutine dirichlet_apply(self, u, side, dim_idx)
        Dirichlet, intent(in) :: self
        real, intent(inout) :: u
        integer, intent(in) :: side, dim_idx
        u = u + self%val + real(side * 10 + dim_idx)
    end subroutine dirichlet_apply

    subroutine neumann_apply(self, u, side, dim_idx)
        Neumann, intent(in) :: self
        real, intent(inout) :: u
        integer, intent(in) :: side, dim_idx
        u = u + self%slope * real(side + dim_idx)
    end subroutine neumann_apply

    elemental function priority_eq(lhs, rhs) result(res)
        Priority, intent(in) :: lhs, rhs
        logical :: res
        res = (lhs%level == rhs%level .and. lhs%tag == rhs%tag)
    end function priority_eq

    elemental function priority_lt(lhs, rhs) result(res)
        Priority, intent(in) :: lhs, rhs
        logical :: res
        if (lhs%level /= rhs%level) then
            res = (lhs%level < rhs%level)
        else
            res = (lhs%tag < rhs%tag)
        end if
    end function priority_lt

end module traits_containers_list_01_m

program traits_containers_list_01
    use containers, only: List, index_of, sort
    use traits_containers_list_01_m
    implicit none

    call test_list_integer()
    call test_list_real()
    call test_list_string()
    call test_list_observer_pattern()
    call test_boundary_conditions_2d()
    call test_list_custom_comparable()
    print *, "ok"

contains

    subroutine test_list_integer()
        List{integer} :: a, b, copy_a
        integer, allocatable :: arr(:)
        integer :: i, popped

        a = List{integer}()
        if (.not. a%is_empty()) error stop 101
        if (a%size() /= 0) error stop 102
        if (a%count() /= 0) error stop 103
        if (a%capacity() /= 0) error stop 104

        call a%reserve(10)
        if (a%capacity() < 10) error stop 105
        if (.not. a%is_empty()) error stop 106

        do i = 1, 12
            call a%append(i * 10)
        end do
        if (a%size() /= 12) error stop 107
        if (a%is_empty()) error stop 108
        if (a%first() /= 10) error stop 109
        if (a%last() /= 120) error stop 110
        if (a%item(5) /= 50) error stop 111

        call a%set_item(5, 55)
        if (a%item(5) /= 55) error stop 112

        ! Insert at beginning, middle, end
        call a%insert(5, 1)
        if (a%first() /= 5 .or. a%size() /= 13) error stop 113
        call a%insert(25, 4)
        if (a%item(4) /= 25 .or. a%size() /= 14) error stop 114
        call a%insert(999, 15)
        if (a%last() /= 999 .or. a%size() /= 15) error stop 115

        ! Remove / remove_at / remove_last / pop
        call a%remove_at(4)
        if (a%item(4) /= 30 .or. a%size() /= 14) error stop 116
        call a%remove(1)
        if (a%first() /= 10 .or. a%size() /= 13) error stop 117
        popped = a%pop()
        if (popped /= 999 .or. a%size() /= 12) error stop 118
        call a%remove_last()
        if (a%last() /= 110 .or. a%size() /= 11) error stop 119

        ! Value semantics: copy is independent
        copy_a = a
        call copy_a%set_item(1, -1)
        if (a%item(1) /= 10) error stop 120
        if (copy_a%item(1) /= -1) error stop 121

        ! From array & append_all & to_array
        b = List([30, 10, 40, 10, 20])
        if (b%size() /= 5) error stop 122
        if (index_of(b, 40) /= 3) error stop 123
        if (index_of(b, 10) /= 2) error stop 124
        if (index_of(b, 99) /= 0) error stop 125

        call sort(b)
        arr = b%to_array()
        if (size(arr) /= 5) error stop 126
        if (any(arr /= [10, 10, 20, 30, 40])) error stop 127

        call a%clear()
        if (.not. a%is_empty() .or. a%size() /= 0) error stop 128
        call a%append_all(b)
        if (a%size() /= 5) error stop 129
        if (a%item(3) /= 20 .or. a%item(5) /= 40) error stop 130

        ! Sort edge cases: empty, 1-element, reverse
        call a%clear()
        call sort(a)
        if (a%size() /= 0) error stop 131
        call a%append(42)
        call sort(a)
        if (a%item(1) /= 42) error stop 132
        call a%clear()
        do i = 20, 1, -1
            call a%append(i)
        end do
        call sort(a)
        do i = 1, 20
            if (a%item(i) /= i) error stop 133
        end do
    end subroutine test_list_integer

    subroutine test_list_real()
        List{real} :: xs
        real, allocatable :: arr(:)

        xs = List([3.5, 1.25, 4.0, 2.5, 1.25])
        if (xs%size() /= 5) error stop 201
        if (index_of(xs, 4.0) /= 3) error stop 202
        if (index_of(xs, 9.5) /= 0) error stop 203

        call sort(xs)
        arr = xs%to_array()
        if (size(arr) /= 5) error stop 204
        if (abs(arr(1) - 1.25) > 1.0e-6) error stop 205
        if (abs(arr(2) - 1.25) > 1.0e-6) error stop 206
        if (abs(arr(3) - 2.5) > 1.0e-6) error stop 207
        if (abs(arr(4) - 3.5) > 1.0e-6) error stop 208
        if (abs(arr(5) - 4.0) > 1.0e-6) error stop 209
    end subroutine test_list_real

    subroutine test_list_string()
        List{class(character(len=:))} :: words, copy_words
        class(character(len=:)), allocatable :: arr(:)
        class(character(len=:)) :: s

        words = List([class(character(len=:)) :: "cherry", "a", "banana", "date"])
        if (words%size() /= 4) error stop 301
        if (words%first() /= "cherry") error stop 302
        if (words%last() /= "date") error stop 303

        call words%append("elderberry")
        call words%insert("apricot", 2)
        if (words%size() /= 6) error stop 304
        if (words%item(2) /= "apricot") error stop 305

        if (index_of(words, "banana") /= 4) error stop 306
        if (index_of(words, "missing") /= 0) error stop 307

        ! Value semantics
        copy_words = words
        call copy_words%set_item(1, "Z")
        if (words%item(1) /= "cherry") error stop 308
        if (copy_words%item(1) /= "Z") error stop 309

        s = words%pop()
        if (s /= "elderberry" .or. words%size() /= 5) error stop 310

        call words%remove_at(2) ! remove "apricot"
        if (words%size() /= 4) error stop 311

        call sort(words)
        arr = words%to_array()
        if (size(arr) /= 4) error stop 312
        if (arr(1) /= "a") error stop 313
        if (arr(2) /= "banana") error stop 314
        if (arr(3) /= "cherry") error stop 315
        if (arr(4) /= "date") error stop 316
    end subroutine test_list_string

    subroutine test_list_observer_pattern()
        Subject :: subj
        integer :: sink

        call subj%attach(AddObserver(5))
        call subj%attach(MulObserver(3))
        call subj%attach(AddObserver(10))
        call subj%attach(MulObserver(2))
        call subj%attach(AddObserver(1))
        call subj%attach(MulObserver(4))
        if (subj%count() /= 6) error stop 401

        sink = 0
        call subj%notify_all(4, sink)
        ! (4+5) + (4*3) + (4+10) + (4*2) + (4+1) + (4*4)
        ! = 9 + 12 + 14 + 8 + 5 + 16 = 64
        if (sink /= 64) error stop 402
    end subroutine test_list_observer_pattern

    subroutine test_boundary_conditions_2d()
        Solver :: solver
        real :: u
        integer :: d, side

        solver%bc(1, 1) = Dirichlet(1.0)
        solver%bc(2, 1) = Neumann(2.0)
        solver%bc(1, 2) = Neumann(0.5)
        solver%bc(2, 2) = Dirichlet(3.0)
        solver%bc(1, 3) = Dirichlet(2.0)
        solver%bc(2, 3) = Dirichlet(4.0)

        u = 0.0
        do d = 1, 3
            do side = 1, 2
                call solver%bc(side, d)%apply(u, side, d)
            end do
        end do
        ! (1,1) Dirichlet(1.0): 1 + 11 = 12.0
        ! (2,1) Neumann(2.0):   2 * 3  =  6.0
        ! (1,2) Neumann(0.5):   0.5*3  =  1.5
        ! (2,2) Dirichlet(3.0): 3 + 22 = 25.0
        ! (1,3) Dirichlet(2.0): 2 + 13 = 15.0
        ! (2,3) Dirichlet(4.0): 4 + 23 = 27.0
        ! Total = 86.5
        if (abs(u - 86.5) > 1.0e-5) error stop 501
    end subroutine test_boundary_conditions_2d

    subroutine test_list_custom_comparable()
        List{Priority} :: ps
        Priority :: p
        call ps%append(Priority(2, 10))
        call ps%append(Priority(1, 30))
        call ps%append(Priority(2, 5))
        call ps%append(Priority(1, 20))

        if (index_of(ps, Priority(2, 5)) /= 3) error stop 601
        if (index_of(ps, Priority(9, 9)) /= 0) error stop 602

        call sort(ps)
        p = ps%item(1)
        if (p%level /= 1 .or. p%tag /= 20) error stop 603
        p = ps%item(2)
        if (p%level /= 1 .or. p%tag /= 30) error stop 604
        p = ps%item(3)
        if (p%level /= 2 .or. p%tag /= 5) error stop 605
        p = ps%item(4)
        if (p%level /= 2 .or. p%tag /= 10) error stop 606
    end subroutine test_list_custom_comparable

end program traits_containers_list_01
