; waits: a lock, freed with a store
declare i32 @air.convert.u.i32.f.f32(float)
declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32, i32)
declare void @air.fence_texture_2d(ptr addrspace(1))
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, i32, i32)

define <{ <4 x i32> }> @shader_main(<4 x float> %0, i32 %1, ptr addrspace(2) %2) {
entry:
  %3 = getelementptr inbounds nuw i8, ptr addrspace(2) %2, i64 16
  %4 = load ptr addrspace(1), ptr addrspace(2) %3, align 8
  %5 = getelementptr inbounds nuw i8, ptr addrspace(2) %2, i64 24
  %6 = load i64, ptr addrspace(2) %5, align 8
  %7 = load ptr addrspace(1), ptr addrspace(2) %2, align 8
  %8 = getelementptr inbounds nuw i8, ptr addrspace(2) %2, i64 8
  %9 = load i64, ptr addrspace(2) %8, align 8
  %.sroa.02.0.vec.extract = extractelement <4 x float> %0, i64 0
  %.sroa.02.4.vec.extract = extractelement <4 x float> %0, i64 1
  %10 = fcmp oge float %.sroa.02.0.vec.extract, f0x4F800000
  %11 = fcmp ule float %.sroa.02.0.vec.extract, 0.000000e+00
  %12 = or i1 %10, %11
  %13 = select i1 %12, float 0.000000e+00, float %.sroa.02.0.vec.extract
  %14 = call i32 @air.convert.u.i32.f.f32(float %13)
  %15 = select i1 %10, i32 -1, i32 %14
  %16 = fcmp oge float %.sroa.02.4.vec.extract, f0x4F800000
  %17 = fcmp ule float %.sroa.02.4.vec.extract, 0.000000e+00
  %18 = or i1 %16, %17
  %19 = select i1 %18, float 0.000000e+00, float %.sroa.02.4.vec.extract
  %20 = call i32 @air.convert.u.i32.f.f32(float %19)
  %21 = select i1 %16, i32 -1, i32 %20
  %22 = insertelement <2 x i32> poison, i32 %15, i64 0
  %23 = insertelement <2 x i32> %22, i32 %21, i64 1
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %7, <2 x i32> %23, <4 x i32> splat (i32 1), i32 0, i32 3)
  call void @air.fence_texture_2d(ptr addrspace(1) %7)
  br label %24

24:
  %25 = and i64 %6, 4294967292
  %.not5 = icmp eq i64 %25, 0
  %26 = select i1 %.not5, ptr addrspace(1) null, ptr addrspace(1) %4
  %27 = cmpxchg ptr addrspace(1) %26, i32 0, i32 1 monotonic monotonic, align 4
  %28 = extractvalue { i32, i1 } %27, 1
  br i1 %28, label %dxil_end, label %24

dxil_end:
  %29 = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %7, <2 x i32> %23, i32 0, i32 3)
  store i32 0, ptr addrspace(1) %26, align 4
  %30 = and i64 %9, 4611686018427387904
  %.not = icmp eq i64 %30, 0
  %31 = extractvalue { <4 x i32>, i8 } %29, 0
  %32 = extractelement <4 x i32> %31, i64 0
  %33 = select i1 %.not, i32 %32, i32 0
  %34 = add i32 %33, %1
  %35 = insertelement <4 x i32> poison, i32 %34, i64 0
  %36 = insertvalue <{ <4 x i32> }> zeroinitializer, <4 x i32> %35, 0
  ret <{ <4 x i32> }> %36
}
