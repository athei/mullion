; ends: an exchange with the value that the one before returned, with the condition at the top
@mullion.zero_row = internal addrspace(2) constant [4 x i32] zeroinitializer

define <{ <4 x i32> }> @shader_main(i32 %0, i32 %1, ptr addrspace(2) %2, ptr addrspace(2) %3) {
entry:
  %4 = load ptr addrspace(1), ptr addrspace(2) %2, align 8
  %5 = getelementptr inbounds nuw i8, ptr addrspace(2) %2, i64 8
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
  %.sroa.19.0.in = phi i1 [ %14, %entry ], [ %31, %after_breakc ]
  %.sroa.13.0 = phi i32 [ 0, %entry ], [ %15, %after_breakc ]
  %.sroa.6.0 = phi i32 [ %13, %entry ], [ %30, %after_breakc ]
  %15 = add i32 %.sroa.13.0, 1
  %16 = load ptr addrspace(2), ptr addrspace(2) %3, align 8
  %17 = getelementptr inbounds nuw i8, ptr addrspace(2) %3, i64 8
  %18 = load i64, ptr addrspace(2) %17, align 8
  %19 = lshr i64 %18, 4
  %20 = trunc i64 %19 to i32
  %.not18 = icmp eq i32 %20, 0
  %21 = select i1 %.not18, ptr addrspace(2) @mullion.zero_row, ptr addrspace(2) %16
  %22 = load i32, ptr addrspace(2) %21, align 4
  %23 = icmp uge i32 %15, %22
  %.not20 = or i1 %23, %.sroa.19.0.in
  br i1 %.not20, label %end_loop, label %after_breakc

after_breakc:
  %24 = add i32 %.sroa.6.0, 1
  %25 = load ptr addrspace(1), ptr addrspace(2) %2, align 8
  %26 = load i64, ptr addrspace(2) %5, align 8
  %27 = and i64 %26, 4294967292
  %.not21 = icmp eq i64 %27, 0
  %28 = select i1 %.not21, ptr addrspace(1) null, ptr addrspace(1) %25
  %29 = cmpxchg ptr addrspace(1) %28, i32 %.sroa.6.0, i32 %24 monotonic monotonic, align 4
  %30 = extractvalue { i32, i1 } %29, 0
  %31 = icmp eq i32 %.sroa.6.0, %30
  br label %loop_entrance

end_loop:
  %32 = insertelement <4 x i32> poison, i32 %15, i64 0
  %33 = insertvalue <{ <4 x i32> }> zeroinitializer, <4 x i32> %32, 0
  ret <{ <4 x i32> }> %33
}
