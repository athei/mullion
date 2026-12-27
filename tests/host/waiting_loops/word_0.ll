; ends: an exchange on the first word, from DXIL
declare i32 @air.convert.u.i32.f.f32(float)

define <{ <4 x i32> }> @shader_main(<4 x float> %0, i32 %1, i32 %2, ptr addrspace(2) %3) {
entry:
  %4 = load ptr addrspace(1), ptr addrspace(2) %3, align 8
  %5 = getelementptr inbounds nuw i8, ptr addrspace(2) %3, i64 8
  %6 = load i64, ptr addrspace(2) %5, align 8
  br label %7

7:
  %8 = and i64 %6, 4294967292
  %.not = icmp eq i64 %8, 0
  %9 = load i32, ptr addrspace(1) %4, align 4
  %10 = select i1 %.not, i32 0, i32 %9
  %11 = add i32 %10, 1
  %12 = select i1 %.not, ptr addrspace(1) null, ptr addrspace(1) %4
  %13 = cmpxchg ptr addrspace(1) %12, i32 %10, i32 %11 monotonic monotonic, align 4
  %14 = extractvalue { i32, i1 } %13, 1
  br i1 %14, label %dxil_end, label %7

dxil_end:
  %.sroa.02.0.vec.extract = extractelement <4 x float> %0, i64 0
  %15 = fcmp oge float %.sroa.02.0.vec.extract, f0x4F800000
  %16 = fcmp ule float %.sroa.02.0.vec.extract, 0.000000e+00
  %17 = or i1 %15, %16
  %18 = select i1 %17, float 0.000000e+00, float %.sroa.02.0.vec.extract
  %19 = call i32 @air.convert.u.i32.f.f32(float %18)
  %20 = and i32 %19, 1
  %21 = select i1 %15, i32 1, i32 %20
  %22 = add i32 %10, %21
  %23 = insertelement <4 x i32> poison, i32 %22, i64 0
  %24 = insertvalue <{ <4 x i32> }> zeroinitializer, <4 x i32> %23, 0
  ret <{ <4 x i32> }> %24
}
