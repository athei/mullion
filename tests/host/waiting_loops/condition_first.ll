; ends: an exchange whose loop has its condition at the top, with a first turn before the loop
@mullion.zero_row = internal addrspace(2) constant [4 x i32] zeroinitializer
declare i32 @air.atomic.global.max.u.i32(ptr addrspace(1), i32, i32, i32, i1)
declare i32 @air.atomic.global.add.u.i32(ptr addrspace(1), i32, i32, i32, i1)

define <{ <4 x i32> }> @shader_main(i32 %0, ptr addrspace(2) %1, ptr addrspace(2) %2) {
entry:
  %3 = getelementptr inbounds nuw i8, ptr addrspace(2) %1, i64 16
  %4 = load ptr addrspace(1), ptr addrspace(2) %3, align 8
  %5 = getelementptr inbounds nuw i8, ptr addrspace(2) %1, i64 24
  %6 = load i64, ptr addrspace(2) %5, align 8
  %7 = and i64 %6, 4294967292
  %.not = icmp eq i64 %7, 0
  %8 = load i32, ptr addrspace(1) %4, align 4
  %9 = select i1 %.not, i32 0, i32 %8
  %10 = add i32 %9, 1
  %11 = select i1 %.not, ptr addrspace(1) null, ptr addrspace(1) %4
  %12 = cmpxchg ptr addrspace(1) %11, i32 %9, i32 %10 monotonic monotonic, align 4
  %13 = extractvalue { i32, i1 } %12, 0
  %14 = icmp eq i32 %9, %13
  br label %loop_entrance

loop_entrance:
  %.sroa.15.0.in = phi i1 [ %14, %entry ], [ %33, %after_breakc ]
  %.sroa.6.0 = phi i32 [ 0, %entry ], [ %15, %after_breakc ]
  %15 = add i32 %.sroa.6.0, 1
  %16 = load ptr addrspace(2), ptr addrspace(2) %2, align 8
  %17 = getelementptr inbounds nuw i8, ptr addrspace(2) %2, i64 8
  %18 = load i64, ptr addrspace(2) %17, align 8
  %19 = lshr i64 %18, 4
  %20 = trunc i64 %19 to i32
  %.not24 = icmp eq i32 %20, 0
  %21 = select i1 %.not24, ptr addrspace(2) @mullion.zero_row, ptr addrspace(2) %16
  %22 = load i32, ptr addrspace(2) %21, align 4
  %23 = icmp uge i32 %15, %22
  %narrow.not = select i1 %23, i1 true, i1 %.sroa.15.0.in
  %.v = select i1 %narrow.not, i32 %15, i32 %.sroa.6.0
  br i1 %narrow.not, label %end_loop, label %after_breakc

after_breakc:
  %24 = load ptr addrspace(1), ptr addrspace(2) %3, align 8
  %25 = load i64, ptr addrspace(2) %5, align 8
  %26 = and i64 %25, 4294967292
  %.not26 = icmp eq i64 %26, 0
  %27 = load i32, ptr addrspace(1) %24, align 4
  %28 = select i1 %.not26, i32 0, i32 %27
  %29 = add i32 %28, 1
  %30 = select i1 %.not26, ptr addrspace(1) null, ptr addrspace(1) %24
  %31 = cmpxchg ptr addrspace(1) %30, i32 %28, i32 %29 monotonic monotonic, align 4
  %32 = extractvalue { i32, i1 } %31, 0
  %33 = icmp eq i32 %28, %32
  br label %loop_entrance

end_loop:
  %34 = getelementptr inbounds nuw i8, ptr addrspace(2) %1, i64 8
  %35 = load i64, ptr addrspace(2) %34, align 8
  %36 = and i64 %35, 4294967292
  %.not27 = icmp eq i64 %36, 0
  %37 = load ptr addrspace(1), ptr addrspace(2) %1, align 8
  %38 = select i1 %.not27, ptr addrspace(1) null, ptr addrspace(1) %37
  %39 = call i32 @air.atomic.global.max.u.i32(ptr addrspace(1) %38, i32 %.v, i32 0, i32 2, i1 true)
  %40 = load i64, ptr addrspace(2) %34, align 8
  %41 = trunc i64 %40 to i32
  %42 = icmp ugt i32 %41, 11
  %43 = load ptr addrspace(1), ptr addrspace(2) %1, align 8
  %44 = getelementptr i8, ptr addrspace(1) %43, i64 8
  %45 = select i1 %42, ptr addrspace(1) %44, ptr addrspace(1) null
  %46 = call i32 @air.atomic.global.add.u.i32(ptr addrspace(1) %45, i32 %.v, i32 0, i32 2, i1 true)
  br i1 %.sroa.15.0.in, label %end_if, label %if_true

end_if:
  %47 = insertelement <4 x i32> poison, i32 %0, i64 0
  %48 = insertvalue <{ <4 x i32> }> zeroinitializer, <4 x i32> %47, 0
  ret <{ <4 x i32> }> %48

if_true:
  %49 = load i64, ptr addrspace(2) %34, align 8
  %50 = and i64 %49, 4294967288
  %.not29 = icmp eq i64 %50, 0
  %51 = load ptr addrspace(1), ptr addrspace(2) %1, align 8
  %52 = getelementptr i8, ptr addrspace(1) %51, i64 4
  %53 = select i1 %.not29, ptr addrspace(1) null, ptr addrspace(1) %52
  %54 = call i32 @air.atomic.global.add.u.i32(ptr addrspace(1) %53, i32 1, i32 0, i32 2, i1 true)
  br label %end_if
}
