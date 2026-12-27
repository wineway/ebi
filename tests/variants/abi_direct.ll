; VM08 reference for a hand-written flag and signed payload. Match the Ebi
; status and output-slot ABI and keep both private calls out of line.
target triple = "x86_64-unknown-linux-gnu"

define internal i32 @direct_make(ptr %out, i8 %flag, i32 %input) noinline nounwind {
  %set = icmp ne i8 %flag, 0
  %payload = select i1 %set, i32 %input, i32 0
  %tag = zext i1 %set to i8
  %first = insertvalue { i32, i8 } zeroinitializer, i32 %payload, 0
  %second = insertvalue { i32, i8 } %first, i8 %tag, 1
  store { i32, i8 } %second, ptr %out, align 1
  ret i32 0
}

define internal i32 @direct_take(ptr %out, { i32, i8 } %pair, i32 %fallback) noinline nounwind {
  %tag = extractvalue { i32, i8 } %pair, 1
  %present = icmp ne i8 %tag, 0
  %payload = extractvalue { i32, i8 } %pair, 0
  %value = select i1 %present, i32 %payload, i32 %fallback
  store i32 %value, ptr %out, align 1
  ret i32 0
}

define i32 @direct_option(ptr %out, i8 %flag, i32 %input, i32 %fallback) noinline nounwind {
  %result = alloca i32
  %storage = alloca { i32, i8 }
  %null = icmp eq ptr %out, null
  br i1 %null, label %invalid, label %valid
invalid:
  ret i32 2
valid:
  %s = call i32 @direct_make(ptr %storage, i8 %flag, i32 %input)
  %pair = load { i32, i8 }, ptr %storage
  %t = call i32 @direct_take(ptr %result, { i32, i8 } %pair, i32 %fallback)
  %value = load i32, ptr %result
  store i32 %value, ptr %out, align 1
  ret i32 0
}
