; ends: an exchange on the word at an index of the draw: the load's address has a mask
@mullion.zero_row = internal addrspace(2) constant [4 x i32] zeroinitializer
declare i32 @air.convert.u.i32.f.f32(float)

define <{ <4 x i32> }> @shader_main(<4 x float> %0, i32 %1, i32 %2, ptr addrspace(2) %3, ptr addrspace(2) %4) {
entry:
  %5 = load ptr addrspace(1), ptr addrspace(2) %3, align 8
  %6 = getelementptr inbounds nuw i8, ptr addrspace(2) %3, i64 8
  %7 = load i64, ptr addrspace(2) %6, align 8
  %8 = load ptr addrspace(2), ptr addrspace(2) %4, align 8
  %9 = getelementptr inbounds nuw i8, ptr addrspace(2) %4, i64 8
  %10 = load i64, ptr addrspace(2) %9, align 8
  %.sroa.02.0.vec.extract = extractelement <4 x float> %0, i64 0
  %.sroa.02.4.vec.extract = extractelement <4 x float> %0, i64 1
  %11 = fcmp oge float %.sroa.02.4.vec.extract, f0x4F800000
  %12 = fcmp ule float %.sroa.02.4.vec.extract, 0.000000e+00
  %13 = or i1 %11, %12
  %14 = select i1 %13, float 0.000000e+00, float %.sroa.02.4.vec.extract
  %15 = call i32 @air.convert.u.i32.f.f32(float %14)
  %16 = shl i32 %15, 4
  %17 = select i1 %11, i32 -16, i32 %16
  %18 = fcmp oge float %.sroa.02.0.vec.extract, f0x4F800000
  %19 = fcmp ule float %.sroa.02.0.vec.extract, 0.000000e+00
  %20 = or i1 %18, %19
  %21 = select i1 %20, float 0.000000e+00, float %.sroa.02.0.vec.extract
  %22 = call i32 @air.convert.u.i32.f.f32(float %21)
  %23 = select i1 %18, i32 -1, i32 %22
  %24 = add i32 %17, %23
  br label %25

25:
  %26 = phi i32 [ 0, %entry ], [ %43, %25 ]
  %27 = zext i32 %24 to i64
  %28 = and i32 %24, 1073741823
  %29 = trunc i64 %7 to i32
  %30 = lshr i32 %29, 2
  %31 = icmp ult i32 %24, %30
  %32 = select i1 %31, i32 %28, i32 0
  %33 = zext nneg i32 %32 to i64
  %34 = getelementptr [4 x i8], ptr addrspace(1) %5, i64 %33
  %35 = load i32, ptr addrspace(1) %34, align 4
  %36 = select i1 %31, i32 %35, i32 0
  %37 = add i32 %36, 1
  %38 = getelementptr [4 x i8], ptr addrspace(1) %5, i64 %27
  %39 = icmp ult i32 %24, %30
  %40 = select i1 %39, ptr addrspace(1) %38, ptr addrspace(1) null
  %41 = cmpxchg ptr addrspace(1) %40, i32 %36, i32 %37 monotonic monotonic, align 4
  %42 = extractvalue { i32, i1 } %41, 0
  %43 = add i32 %26, 1
  %44 = lshr i64 %10, 4
  %45 = trunc i64 %44 to i32
  %.not = icmp eq i32 %45, 0
  %46 = select i1 %.not, ptr addrspace(2) @mullion.zero_row, ptr addrspace(2) %8
  %47 = load i32, ptr addrspace(2) %46, align 4
  %48 = icmp ult i32 %43, %47
  %49 = icmp ne i32 %42, %36
  %50 = and i1 %49, %48
  br i1 %50, label %25, label %dxil_end

dxil_end:
  %51 = insertelement <4 x i32> poison, i32 %43, i64 0
  %52 = insertvalue <{ <4 x i32> }> zeroinitializer, <4 x i32> %51, 0
  ret <{ <4 x i32> }> %52
}
