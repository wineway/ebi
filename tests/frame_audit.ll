target triple = "x86_64-unknown-linux-gnu"

declare i32 @ebi_rt_v1_stack_push(ptr, ptr, i64, i64, ptr)
declare i32 @ebi_rt_v1_stack_pop(ptr, ptr)
declare i32 @external(ptr)
declare void @llvm.memset.inline.p0.i64(ptr, i8, i64 immarg, i1 immarg)

define internal i32 @zero() noinline noredzone {
  ret i32 3
}

define i32 @redzone() noinline {
  ret i32 1
}

@red_alias = alias i32 (), ptr @redzone

define private i32 @private_helper() noinline noredzone {
  ret i32 23
}

define i32 @private_user() noinline noredzone {
  %r = call i32 @private_helper()
  ret i32 %r
}

define internal i32 @nested(ptr %out, ptr %ctx) noinline noredzone {
  %buf = alloca [256 x i8], align 16
  call void @llvm.memset.inline.p0.i64(ptr %buf, i8 0, i64 256, i1 false)
  %status = call i32 @ebi_rt_v1_stack_push(ptr %out, ptr %ctx, i64 256, i64 1, ptr %buf)
  %leave = call i32 @ebi_rt_v1_stack_pop(ptr %ctx, ptr %buf)
  ret i32 %status
}

define i32 @entry(ptr %out, ptr %ctx) noinline noredzone {
  %x = call i32 @nested(ptr %out, ptr %ctx)
  %y = call i32 @zero()
  %z = add i32 %x, %y
  ret i32 %z
}

define internal i32 @recursive(i32 %x) noinline noredzone {
  %r = call i32 @recursive(i32 %x)
  %v = add i32 %x, %r
  ret i32 %v
}

define i32 @dynamic(ptr %out, ptr %ctx, i64 %n) noinline noredzone {
  %buf = alloca i8, i64 %n
  %status = call i32 @ebi_rt_v1_stack_push(ptr %out, ptr %ctx, i64 %n, i64 1, ptr %buf)
  ret i32 %status
}

define i32 @unverified(ptr %slot) noinline noredzone {
  %v = call i32 @external(ptr %slot)
  ret i32 %v
}

define i32 @indirect(ptr %f) noinline noredzone {
  %v = call i32 %f()
  ret i32 %v
}

define i128 @libcall(i128 %n, i128 %d) noinline noredzone {
  %v = sdiv i128 %n, %d
  ret i128 %v
}

define i32 @many(i32 %a, i32 %b, i32 %c, i32 %d, i32 %e, i32 %f, i32 %g) noredzone {
  ret i32 %g
}

define i32 @realign(ptr %out, ptr %ctx) noinline noredzone {
  %bytes = alloca [256 x i8], align 64
  %status = call i32 @ebi_rt_v1_stack_push(ptr %out, ptr %ctx, i64 256, i64 64, ptr %bytes)
  ret i32 %status
}
