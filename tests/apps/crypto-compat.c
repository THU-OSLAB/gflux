/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <openssl/evp.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "crypto FAIL line %d: %s\n", __LINE__, #x); exit(2); } } while (0)
#define LOAD(name) __typeof__(&name) call_##name = (__typeof__(&name))dlsym(library, #name); CHECK(call_##name)

static void check_execution_bytes(void *symbol, const char *path)
{
	Dl_info info;
	Elf64_Ehdr header;
	Elf64_Phdr segment;
	unsigned char bytes[4096];
	unsigned int checked = 0;
	int fd = open(path, O_RDONLY);

	CHECK(fd >= 0 && dladdr(symbol, &info) && info.dli_fbase);
	CHECK(pread(fd, &header, sizeof(header), 0) == sizeof(header));
	CHECK(!memcmp(header.e_ident, ELFMAG, SELFMAG) && header.e_phentsize == sizeof(segment));
	for (unsigned int i = 0; i < header.e_phnum; i++) {
		CHECK(pread(fd, &segment, sizeof(segment), header.e_phoff + i * sizeof(segment)) == sizeof(segment));
		if (segment.p_type != PT_LOAD || !(segment.p_flags & PF_X)) continue;
		for (size_t offset = 0; offset < segment.p_filesz;) {
			size_t count = segment.p_filesz - offset;
			if (count > sizeof(bytes)) count = sizeof(bytes);
			CHECK(pread(fd, bytes, count, segment.p_offset + offset) == (ssize_t)count);
			CHECK(!memcmp(bytes, (const char *)info.dli_fbase + segment.p_vaddr + offset, count));
			offset += count;
		}
		checked++;
	}
	CHECK(checked && !close(fd));
}

int main(int argc, char **argv)
{
	static const unsigned char sha256_abc[32] = {
		0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
		0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad };
	static const unsigned char aes_expected[16] = {
		0x69,0xc4,0xe0,0xd8,0x6a,0x7b,0x04,0x30,0xd8,0xcd,0xb7,0x80,0x70,0xb4,0xc5,0x5a };
	unsigned char digest[64], key[16], plain[16], cipher[32];
	unsigned int digest_length;
	int written, final;
	CHECK(argc == 2);
	alarm(60);
	void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!library) fprintf(stderr, "dlopen: %s\n", dlerror());
	CHECK(library);
	LOAD(EVP_sha256); LOAD(EVP_Digest);
	check_execution_bytes((void *)call_EVP_Digest, argv[1]);
	LOAD(EVP_CIPHER_CTX_new); LOAD(EVP_CIPHER_CTX_free); LOAD(EVP_aes_128_ecb);
	LOAD(EVP_EncryptInit_ex); LOAD(EVP_CIPHER_CTX_set_padding);
	LOAD(EVP_EncryptUpdate); LOAD(EVP_EncryptFinal_ex);
	LOAD(EVP_PKEY_Q_keygen); LOAD(EVP_PKEY_free);
	LOAD(EVP_MD_CTX_new); LOAD(EVP_MD_CTX_free);
	LOAD(EVP_DigestSignInit); LOAD(EVP_DigestSign);
	LOAD(EVP_DigestVerifyInit); LOAD(EVP_DigestVerify);
	CHECK(call_EVP_Digest("abc", 3, digest, &digest_length, call_EVP_sha256(), NULL));
	CHECK(digest_length == 32 && !memcmp(digest, sha256_abc, 32));
	for (unsigned int i = 0; i < 16; i++) { key[i] = i; plain[i] = i * 0x11; }
	EVP_CIPHER_CTX *cipher_ctx = call_EVP_CIPHER_CTX_new();
	CHECK(cipher_ctx && call_EVP_EncryptInit_ex(cipher_ctx, call_EVP_aes_128_ecb(), NULL, key, NULL));
	CHECK(call_EVP_CIPHER_CTX_set_padding(cipher_ctx, 0));
	CHECK(call_EVP_EncryptUpdate(cipher_ctx, cipher, &written, plain, 16));
	CHECK(call_EVP_EncryptFinal_ex(cipher_ctx, cipher + written, &final));
	CHECK(written + final == 16 && !memcmp(cipher, aes_expected, 16));
	call_EVP_CIPHER_CTX_free(cipher_ctx);
	const char *curves[] = { "P-256", "P-521" };
	for (unsigned int i = 0; i < 2; i++) {
		unsigned char signature[256];
		size_t length = sizeof(signature);
		EVP_PKEY *ec = call_EVP_PKEY_Q_keygen(NULL, NULL, "EC", curves[i]);
		EVP_MD_CTX *sign = call_EVP_MD_CTX_new(), *verify = call_EVP_MD_CTX_new();
		CHECK(ec && sign && verify);
		CHECK(call_EVP_DigestSignInit(sign, NULL, call_EVP_sha256(), NULL, ec) == 1);
		CHECK(call_EVP_DigestSign(sign, signature, &length, (const unsigned char *)"message", 7) == 1);
		CHECK(call_EVP_DigestVerifyInit(verify, NULL, call_EVP_sha256(), NULL, ec) == 1);
		CHECK(call_EVP_DigestVerify(verify, signature, length, (const unsigned char *)"message", 7) == 1);
		signature[0] ^= 1;
		CHECK(call_EVP_DigestVerify(verify, signature, length, (const unsigned char *)"message", 7) != 1);
		call_EVP_MD_CTX_free(sign); call_EVP_MD_CTX_free(verify); call_EVP_PKEY_free(ec);
	}
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		CHECK(call_EVP_Digest("abc", 3, digest, &digest_length, call_EVP_sha256(), NULL));
		CHECK(digest_length == 32 && !memcmp(digest, sha256_abc, 32));
		_exit(0);
	}
	int result;
	CHECK(waitpid(child, &result, 0) == child && WIFEXITED(result) && !WEXITSTATUS(result));
	CHECK(!dlclose(library));
	puts("CRYPTO_COMPAT passed: original_text=1 sha256=1 aes128_vector=1 p256=1 p521=1 invalid_signature=1 fork=1");
	return 0;
}
