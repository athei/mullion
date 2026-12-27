; ends: an exchange in a globallycoherent view, whose table is read for the load and for the exchange
@mullion.zero_row = internal addrspace(2) constant [4 x i32] zeroinitializer
declare i32 @air.atomic.global.load.i32(ptr addrspace(1), i32, i32, i1)

define <{ <4 x i32> }> @shader_main(i32 %0, i32 %1, ptr addrspace(2) %2, ptr addrspace(2) %3) {
entry:
  %4 = load ptr addrspace(1), ptr addrspace(2) %2, align 8
  %5 = getelementptr inbounds nuw i8, ptr addrspace(2) %2, i64 8
  %6 = load i64, ptr addrspace(2) %5, align 8
  %7 = and i64 %6, 4294967292
  %.not = icmp eq i64 %7, 0
  %8 = call i32 @air.atomic.global.load.i32(ptr addrspace(1) %4, i32 0, i32 2, i1 true)
  %9 = select i1 %.not, i32 0, i32 %8
  %10 = add i32 %9, 1
  %11 = load ptr addrspace(1), ptr addrspace(2) %2, align 8
  %12 = load i64, ptr addrspace(2) %5, align 8
  %13 = and i64 %12, 4294967292
  %.not18 = icmp eq i64 %13, 0
  %14 = select i1 %.not18, ptr addrspace(1) null, ptr addrspace(1) %11
  %15 = cmpxchg ptr addrspace(1) %14, i32 %9, i32 %10 monotonic monotonic, align 4
  %16 = extractvalue { i32, i1 } %15, 0
  %17 = icmp eq i32 %9, %16
  br label %loop_entrance

loop_entrance:
  %.sroa.14.0.in = phi i1 [ %17, %entry ], [ %39, %after_breakc ]
  %.sroa.6.0 = phi i32 [ 0, %entry ], [ %18, %after_breakc ]
  %18 = add i32 %.sroa.6.0, 1
  %19 = load ptr addrspace(2), ptr addrspace(2) %3, align 8
  %20 = getelementptr inbounds nuw i8, ptr addrspace(2) %3, i64 8
  %21 = load i64, ptr addrspace(2) %20, align 8
  %22 = lshr i64 %21, 4
  %23 = trunc i64 %22 to i32
  %.not19 = icmp eq i32 %23, 0
  %24 = select i1 %.not19, ptr addrspace(2) @mullion.zero_row, ptr addrspace(2) %19
  %25 = load i32, ptr addrspace(2) %24, align 4
  %26 = icmp uge i32 %18, %25
  %.not21 = or i1 %26, %.sroa.14.0.in
  br i1 %.not21, label %end_loop, label %after_breakc

after_breakc:
  %27 = load ptr addrspace(1), ptr addrspace(2) %2, align 8
  %28 = load i64, ptr addrspace(2) %5, align 8
  %29 = and i64 %28, 4294967292
  %.not22 = icmp eq i64 %29, 0
  %30 = call i32 @air.atomic.global.load.i32(ptr addrspace(1) %27, i32 0, i32 2, i1 true)
  %31 = select i1 %.not22, i32 0, i32 %30
  %32 = add i32 %31, 1
  %33 = load ptr addrspace(1), ptr addrspace(2) %2, align 8
  %34 = load i64, ptr addrspace(2) %5, align 8
  %35 = and i64 %34, 4294967292
  %.not23 = icmp eq i64 %35, 0
  %36 = select i1 %.not23, ptr addrspace(1) null, ptr addrspace(1) %33
  %37 = cmpxchg ptr addrspace(1) %36, i32 %31, i32 %32 monotonic monotonic, align 4
  %38 = extractvalue { i32, i1 } %37, 0
  %39 = icmp eq i32 %31, %38
  br label %loop_entrance

end_loop:
  %40 = insertelement <4 x i32> poison, i32 %18, i64 0
  %41 = insertvalue <{ <4 x i32> }> zeroinitializer, <4 x i32> %40, 0
  ret <{ <4 x i32> }> %41
}
