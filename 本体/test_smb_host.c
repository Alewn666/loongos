/* test_smb_host.c —— rust/smb_crypto.rs 密码学向量单测（第 19 组宿主守卫）
 * 覆盖：MD4 / MD5 / HMAC-MD5 / HMAC-SHA256 / SHA-512 / AES-CMAC /
 *       SP800-108 KDF / NTLMv2（NTOWFv2 + Proof + SessionBaseKey）
 * 编译：cc -std=gnu11 -O2 -I. test_smb_host.c rust/host_stubs.c rust/libloongrust_host.a
 * 全部期望值由 Python(hashlib + pycryptodome + impacket) 独立计算。 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

extern int smb_md4(const unsigned char *d, unsigned int n, unsigned char *o);
extern int smb_md5(const unsigned char *d, unsigned int n, unsigned char *o);
extern int smb_hmac_md5(const unsigned char *k, unsigned int kl, const unsigned char *d, unsigned int dl, unsigned char *o);
extern int smb_hmac_sha256(const unsigned char *k, unsigned int kl, const unsigned char *d, unsigned int dl, unsigned char *o);
extern int smb_sha512(const unsigned char *d, unsigned int n, unsigned char *o);
extern int smb_aes_cmac(const unsigned char *k, const unsigned char *d, unsigned int n, unsigned char *o);
extern int smb_kdf(const unsigned char *k, unsigned int kl, const unsigned char *label, unsigned int ll,
                   const unsigned char *ctx, unsigned int cl, unsigned char *o, unsigned int ol);
extern int smb_ntlmv2_proof(const unsigned char *user, unsigned int ul, const unsigned char *dom, unsigned int dl,
                            const unsigned char *pass, unsigned int pl, const unsigned char *sc,
                            const unsigned char *ti, unsigned int til, const unsigned char *ts8,
                            const unsigned char *cc, unsigned char *proof, unsigned char *skey);

static int pass = 0, fail = 0;
static void chk(int c, const char *name)
{
    if (c) pass++;
    else { fail++; printf("[FAIL] %s\n", name); }
}
static void hex2bin(const char *h, unsigned char *o, int n)
{
    for (int i = 0; i < n; i++) {
        unsigned v = 0;
        for (int k = 0; k < 2; k++) {
            char c = h[i * 2 + k];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
            else v |= (unsigned)(c - 'A' + 10);
        }
        o[i] = (unsigned char)v;
    }
}
static int eqhex(const unsigned char *b, const char *h, int n)
{
    unsigned char t[64];
    hex2bin(h, t, n);
    return memcmp(b, t, (size_t)n) == 0;
}

int main(void)
{
    unsigned char out[64];

    smb_md4((const unsigned char *)"abc", 3, out);
    chk(eqhex(out, "a448017aaf21d8525fc10ae87aa6729d", 16), "md4(abc)");
    smb_md4((const unsigned char *)"", 0, out);
    chk(eqhex(out, "31d6cfe0d16ae931b73c59d7e0c089c0", 16), "md4(empty)");
    /* 跨越 64 字节块边界的 MD4（两段尾部情形） */
    {
        unsigned char buf[130];
        for (int i = 0; i < 130; i++) buf[i] = (unsigned char)('a' + (i % 26));
        smb_md4(buf, 56, out);      /* 56B：需两块 */
        chk(eqhex(out, "e72e93b48028e33f5cf0fa49017436c5", 16), "md4(56B)");
        smb_md4(buf, 64, out);
        chk(eqhex(out, "0e15e9469255749a626ab50d260ca5de", 16), "md4(64B)");
    }

    smb_md5((const unsigned char *)"abc", 3, out);
    chk(eqhex(out, "900150983cd24fb0d6963f7d28e17f72", 16), "md5(abc)");
    smb_md5((const unsigned char *)"", 0, out);
    chk(eqhex(out, "d41d8cd98f00b204e9800998ecf8427e", 16), "md5(empty)");

    smb_hmac_md5((const unsigned char *)"Jefe", 4, (const unsigned char *)"what do ya want for nothing?", 28, out);
    chk(eqhex(out, "750c783e6ab0b503eaa86e310a5db738", 16), "hmac-md5 rfc2202");

    smb_hmac_sha256((const unsigned char *)"Jefe", 4, (const unsigned char *)"what do ya want for nothing?", 28, out);
    chk(eqhex(out, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", 32), "hmac-sha256 rfc4231");

    smb_sha512((const unsigned char *)"abc", 3, out);
    chk(eqhex(out, "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                   "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f", 64), "sha512(abc)");
    /* SHA-512 多块（>112 字节） */
    {
        unsigned char buf[300];
        for (int i = 0; i < 300; i++) buf[i] = (unsigned char)(i & 0xff);
        smb_sha512(buf, 300, out);
        chk(eqhex(out, "f1dca2eb677b303265b0b9baff0e061202818f35c1470a69bbaa9bb66025e948"
                       "d90e565e69642506c6213aef3cf9e929357a59da263deb34d1236dbdcda279b3", 64), "sha512(300B dummy-skip)");
    }

    {
        unsigned char key[16], msg[64], m[40];
        hex2bin("2b7e151628aed2a6abf7158809cf4f3c", key, 16);
        /* RFC 4493 例 1：空消息 */
        chk(smb_aes_cmac(key, msg, 0, out) == 16 && eqhex(out, "bb1d6929e95937287fa37d129b756746", 16), "cmac empty");
        /* 例 2：16 字节 */
        hex2bin("6bc1bee22e409f96e93d7e117393172a", msg, 16);
        smb_aes_cmac(key, msg, 16, out);
        chk(eqhex(out, "070a16b46b4d4144f79bdd9dd04a287c", 16), "cmac 16B");
        /* 例 3：40 字节 */
        hex2bin("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e5130c81c46a35ce411", msg, 40);
        smb_aes_cmac(key, msg, 40, out);
        chk(eqhex(out, "dfa66747de9ae63030ca32611497c827", 16), "cmac 40B");
        /* 例 4：64 字节 */
        hex2bin("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
                "30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710", msg, 64);
        smb_aes_cmac(key, msg, 64, out);
        chk(eqhex(out, "51f0bebf7e3b9d92fc49741779363cfe", 16), "cmac 64B");
        (void)m;
    }

    {
        unsigned char key[16], ctx[64];
        hex2bin("00112233445566778899aabbccddeeff", key, 16);
        for (int i = 0; i < 64; i++) ctx[i] = (unsigned char)i;
        const char label[] = "SMBSigningKey\0";  /* 含结尾 NUL */
        smb_kdf(key, 16, (const unsigned char *)label, 14, ctx, 64, out, 16);
        chk(eqhex(out, "48c8899c37453f38489f0c07a48e805b", 16), "sp800-108 kdf");
    }

    {
        unsigned char ti[64], ts[8] = {0}, sc[8], cc[8], proof[16], skey[16];
        int tl = 0;
        unsigned char d[] = "Domain", s[] = "Server";
        /* AV_PAIR: NbDomainName(2), NbComputerName(1), Timestamp(7), EOL */
        ti[tl++] = 2; ti[tl++] = 0; ti[tl++] = (unsigned char)(sizeof(d) * 2 - 2); ti[tl++] = 0;
        for (int i = 0; i < (int)sizeof(d) - 1; i++) { ti[tl++] = d[i]; ti[tl++] = 0; }
        ti[tl++] = 1; ti[tl++] = 0; ti[tl++] = (unsigned char)(sizeof(s) * 2 - 2); ti[tl++] = 0;
        for (int i = 0; i < (int)sizeof(s) - 1; i++) { ti[tl++] = s[i]; ti[tl++] = 0; }
        ti[tl++] = 7; ti[tl++] = 0; ti[tl++] = 8; ti[tl++] = 0;
        for (int i = 0; i < 8; i++) ti[tl++] = 0;
        ti[tl++] = 0; ti[tl++] = 0; ti[tl++] = 0; ti[tl++] = 0;
        hex2bin("0123456789abcdef", sc, 8);
        hex2bin("ffffff0011223344", cc, 8);
        int r = smb_ntlmv2_proof((const unsigned char *)"User", 4, (const unsigned char *)"Domain", 6,
                                 (const unsigned char *)"Password", 8, sc, ti, (unsigned)tl, ts, cc, proof, skey);
        chk(r == 0 && eqhex(proof, "74724c67f8a40f41f0bb9071c744683a", 16), "ntlmv2 NTProofStr");
        chk(eqhex(skey, "d48245463aa57d63af473e0d805f3e12", 16), "ntlmv2 SessionBaseKey");
    }

    printf("smb_crypto host tests: pass=%d fail=%d\n", pass, fail);
    return fail ? 1 : 0;
}
