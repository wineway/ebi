; ABI probes, independent of Ebi source lowering.
target triple = "x86_64-unknown-linux-gnu"

declare i32 @ebi_rt_v1_alloc(ptr, ptr, i64)
declare i32 @ebi_rt_v1_write(ptr, i64, i64, ptr, i64)
declare i32 @ebi_rt_v1_drop(ptr, i64)
declare i32 @ebi_rt_v1_freeze(ptr, ptr, i64)

; Two same-shaped owners expose accidental substitution of the wrong handle.
define i64 @rt_forward(i64 %first, i64 %other) noinline {
  ret i64 %first
}

define i32 @rt_result(ptr %out, ptr %context, i64 %owner, i64 %other) noinline {
  store i64 %owner, ptr %out, align 8
  ret i32 0
}

; Preserve the first failure. Allocation failure creates no owner, write
; failure drops once, and freeze takes over even on its exceptional path.
define i32 @rt_packet(ptr %out, ptr %ctx, ptr %data, i64 %size) noinline {
entry:
  %slot = alloca i64, align 8
  %alloc = call i32 @ebi_rt_v1_alloc(ptr %slot, ptr %ctx, i64 %size)
  %have = icmp eq i32 %alloc, 0
  br i1 %have, label %fill, label %failed
failed:
  ret i32 %alloc
fill:
  %handle = load i64, ptr %slot, align 8
  %write = call i32 @ebi_rt_v1_write(ptr %ctx, i64 %handle, i64 0, ptr %data, i64 %size)
  %written = icmp eq i32 %write, 0
  br i1 %written, label %freeze, label %cleanup
cleanup:
  %drop = call i32 @ebi_rt_v1_drop(ptr %ctx, i64 %handle)
  ret i32 %write
freeze:
  %status = call i32 @ebi_rt_v1_freeze(ptr %out, ptr %ctx, i64 %handle)
  ret i32 %status
}
