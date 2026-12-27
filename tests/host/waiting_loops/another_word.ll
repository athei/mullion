; waits: an exchange with what another word of the buffer holds
declare <4 x i32> @air.convert.u.v4i32.f.v4f32(<4 x float>)
declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32, i32)
declare void @air.fence_texture_2d(ptr addrspace(1))
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, i32, i32)

define <{ <4 x i32> }> @shader_main(<4 x float> %0, i32 %1, ptr addrspace(2) %2) {
entry:
  %3 = shufflevector <4 x float> %0, <4 x float> poison, <4 x i32> <i32 0, i32 1, i32 1, i32 1>
  %4 = fcmp oge <4 x float> %3, splat (float f0x4F800000)
  %5 = fcmp ule <4 x float> %3, zeroinitializer
  %6 = or <4 x i1> %4, %5
  %7 = select <4 x i1> %6, <4 x float> zeroinitializer, <4 x float> %3
  %8 = call <4 x i32> @air.convert.u.v4i32.f.v4f32(<4 x float> %7)
  %9 = select <4 x i1> %4, <4 x i32> <i32 -1, i32 -1, i32 poison, i32 -1>, <4 x i32> %8
  %10 = extractelement <4 x i32> %9, i64 0
  %11 = load ptr addrspace(1), ptr addrspace(2) %2, align 8
  %12 = insertelement <2 x i32> <i32 poison, i32 0>, i32 %10, i64 0
  %13 = extractelement <4 x i32> %9, i64 3
  %14 = insertelement <2 x i32> %12, i32 %13, i64 1
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %11, <2 x i32> %14, <4 x i32> splat (i32 1), i32 0, i32 3)
  call void @air.fence_texture_2d(ptr addrspace(1) %11)
  %15 = getelementptr inbounds nuw i8, ptr addrspace(2) %2, i64 16
  %16 = load ptr addrspace(1), ptr addrspace(2) %15, align 8
  %17 = getelementptr inbounds nuw i8, ptr addrspace(2) %2, i64 24
  %18 = load i64, ptr addrspace(2) %17, align 8
  %19 = trunc i64 %18 to i32
  %20 = icmp ugt i32 %19, 19
  %.idx = select i1 %20, i64 16, i64 0
  %21 = getelementptr i8, ptr addrspace(1) %16, i64 %.idx
  %22 = load i32, ptr addrspace(1) %21, align 4
  %23 = select i1 %20, i32 %22, i32 0
  %24 = getelementptr i8, ptr addrspace(1) %16, i64 20
  %25 = icmp ugt i32 %19, 23
  %26 = select i1 %25, ptr addrspace(1) %24, ptr addrspace(1) null
  %27 = cmpxchg ptr addrspace(1) %26, i32 %23, i32 %23 monotonic monotonic, align 4
  br label %loop_entrance

loop_entrance:
  %.pn = phi { i32, i1 } [ %27, %entry ], [ %39, %after_breakc ]
  %.sroa.23.0 = phi i32 [ %23, %entry ], [ %35, %after_breakc ]
  %.sroa.20.0 = extractvalue { i32, i1 } %.pn, 0
  %28 = icmp eq i32 %.sroa.23.0, %.sroa.20.0
  br i1 %28, label %end_loop, label %after_breakc

after_breakc:
  %29 = load ptr addrspace(1), ptr addrspace(2) %15, align 8
  %30 = load i64, ptr addrspace(2) %17, align 8
  %31 = trunc i64 %30 to i32
  %32 = icmp ugt i32 %31, 19
  %.idx14 = select i1 %32, i64 16, i64 0
  %33 = getelementptr i8, ptr addrspace(1) %29, i64 %.idx14
  %34 = load i32, ptr addrspace(1) %33, align 4
  %35 = select i1 %32, i32 %34, i32 0
  %36 = getelementptr i8, ptr addrspace(1) %29, i64 20
  %37 = icmp ugt i32 %31, 23
  %38 = select i1 %37, ptr addrspace(1) %36, ptr addrspace(1) null
  %39 = cmpxchg ptr addrspace(1) %38, i32 %35, i32 %35 monotonic monotonic, align 4
  br label %loop_entrance

end_loop:
  %40 = getelementptr inbounds nuw i8, ptr addrspace(2) %2, i64 8
  %41 = extractelement <4 x i32> %9, i64 1
  %42 = load ptr addrspace(1), ptr addrspace(2) %2, align 8
  %43 = load i64, ptr addrspace(2) %40, align 8
  %44 = and i64 %43, 4611686018427387904
  %.not = icmp eq i64 %44, 0
  %45 = insertelement <2 x i32> %12, i32 %41, i64 1
  %46 = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %42, <2 x i32> %45, i32 0, i32 3)
  %47 = extractvalue { <4 x i32>, i8 } %46, 0
  %48 = extractelement <4 x i32> %47, i64 0
  %49 = select i1 %.not, i32 %48, i32 0
  %50 = add i32 %49, %1
  %51 = insertelement <4 x i32> poison, i32 %50, i64 0
  %52 = insertvalue <{ <4 x i32> }> zeroinitializer, <4 x i32> %51, 0
  ret <{ <4 x i32> }> %52
}
