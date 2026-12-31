// SPDX-License-Identifier: MIT
// Test cases for queries/memset-check.ql.
// Self-contained: standard and liboqs functions are stubbed so no headers are needed.

#define NULL ((void *)0)

typedef unsigned long size_t;

void *memset(void *s, int c, size_t n);
void free(void *ptr);
void OQS_MEM_cleanse(void *ptr, size_t len);
void OQS_MEM_insecure_free(void *ptr);
void OQS_MEM_secure_free(void *ptr, size_t len);
void use(const void *ptr);

struct key_ctx {
	unsigned char sk[32];
	unsigned char *heap_sk;
	int status;
};

void bad_local_array_wiped(void) {
	unsigned char sk[32];
	use(sk);
	memset(sk, 0, sizeof(sk)); // BAD
}

void bad_local_struct_wiped(void) {
	struct key_ctx ctx;
	use(&ctx);
	memset(&ctx, 0, sizeof(ctx)); // BAD
}

void bad_local_field_wiped_unrelated_return(void) {
	struct key_ctx ctx;
	ctx.status = 1;
	use(ctx.sk);
	memset(ctx.sk, 0, sizeof(ctx.sk)); // BAD
	(void)ctx.status;
}

void bad_heap_freed_after_memset(unsigned char *p) {
	use(p);
	memset(p, 0, 32); // BAD
	OQS_MEM_insecure_free(p);
}

void bad_struct_member_freed_after_memset(struct key_ctx *ctx) {
	use(ctx->heap_sk);
	memset(ctx->heap_sk, 0, 32); // BAD
	if (ctx->heap_sk != NULL) {
		free(ctx->heap_sk);
	}
}

void bad_loop_scoped_wipe(void) {
	for (int i = 0; i < 4; i++) {
		unsigned char tmp[16];
		use(tmp);
		memset(tmp, 0, sizeof(tmp)); // BAD
	}
}

void bad_cast_and_offset_wipe(void) {
	unsigned char sk[32];
	use(sk);
	memset((void *)&sk[0], 0, sizeof(sk)); // BAD
}

int bad_error_path_wipe(int err) {
	unsigned char sk[32];
	use(sk);
	if (err) {
		memset(sk, 0, sizeof(sk)); // BAD
		return -1;
	}
	use(sk);
	return 0;
}

void good_fallback_init(int err) {
	unsigned char sk[32];
	if (err) {
		memset(sk, 0, sizeof(sk));
	} else {
		use(sk);
	}
	use(sk);
}

void good_local_init_used(void) {
	unsigned char buf[32];
	memset(buf, 0, sizeof(buf));
	use(buf);
}

void good_struct_field_init_used(void) {
	struct key_ctx ctx;
	memset(ctx.sk, 0, sizeof(ctx.sk));
	use(ctx.sk);
}

void good_param_init(struct key_ctx *ctx) {
	memset(ctx->sk, 0, sizeof(ctx->sk));
}

void good_out_param_pointer(unsigned char *out) {
	unsigned char *p = out;
	memset(p, 0, 32);
}

void good_local_struct_heap_field(unsigned char *out) {
	struct key_ctx ctx;
	ctx.heap_sk = out;
	memset(ctx.heap_sk, 0, 32);
}

void good_cleanse_used(unsigned char *p) {
	unsigned char sk[32];
	use(sk);
	OQS_MEM_cleanse(sk, sizeof(sk));
	OQS_MEM_secure_free(p, 32);
}

void good_non_zero_fill(void) {
	unsigned char buf[16];
	memset(buf, 0xaa, sizeof(buf));
}

void good_ignored(void) {
	unsigned char buf[32];
	use(buf);
	memset(buf, 0, sizeof(buf)); // IGNORE memset-check
}
