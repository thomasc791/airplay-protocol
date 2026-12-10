#include "srp.hpp"

#include "crypto.hpp"

#include <memory>
#include <openssl/bn.h>
#include <openssl/crypto.h>

namespace {

constexpr const char *kN3072 =
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A08798E3404DDEF9519B3CD3A431B"
    "302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7EDEE386BFB5A899FA5AE9F24117C4B1FE6"
    "49286651ECE45B3DC2007CB8A163BF0598DA48361C55D39A69163FA8FD24CF5F83655D23DCA3AD961C62F356208552BB9ED529077096966D"
    "670C354E4ABC9804F1746C08CA18217C32905E462E36CE3BE39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF695581718"
    "3995497CEA956AE515D2261898FA051015728E5A8AAAC42DAD33170D04507A33A85521ABDF1CBA64ECFB850458DBEF0A8AEA71575D060C7D"
    "B3970F85A6E1E4C7ABF5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6BF12FFA06D98A0864D87602733EC86A64521F2B18177B200C"
    "BBE117577A615D6C770988C0BAD946E208E24FA074E5AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF";
constexpr int kLen = 384;

struct BnFree {
  void operator()(BIGNUM *b) const { BN_clear_free(b); }
};
using Bn = std::unique_ptr<BIGNUM, BnFree>;

Bn bn() { return Bn(BN_new()); }
Bn bn(ByteView b) { return Bn(BN_bin2bn(b.data(), int(b.size()), nullptr)); }

Bytes bytes(const BIGNUM *b, int pad = 0) {
  Bytes out(std::max(BN_num_bytes(b), pad));
  BN_bn2binpad(b, out.data(), int(out.size()));
  return out;
}

struct Group {
  Bn N, g, k;
  Group() : N(bn()), g(bn()) {
    BIGNUM *n = N.get();
    BN_hex2bn(&n, kN3072);
    BN_set_word(g.get(), 5);
    k = bn(sha512({bytes(N.get()), bytes(g.get(), kLen)}));
  }
};

const Group &group() {
  static const Group g;
  return g;
}

}

SrpServer::SrpServer(std::string_view user, std::string_view pin)
    : user_(user), salt_(random_bytes(16)), v_(BN_new()), b_(BN_new()) {
  auto &G = group();
  std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)> ctx(BN_CTX_new(), BN_CTX_free);
  std::string up = user_ + ':' + std::string(pin);
  Bn x = bn(sha512({salt_, sha512({view(up)})}));
  BN_mod_exp(v_, G.g.get(), x.get(), G.N.get(), ctx.get());
  BN_rand(b_, 512, BN_RAND_TOP_ANY, BN_RAND_BOTTOM_ANY);
  Bn kv = bn(), gb = bn(), B = bn();
  BN_mod_mul(kv.get(), G.k.get(), v_, G.N.get(), ctx.get());
  BN_mod_exp(gb.get(), G.g.get(), b_, G.N.get(), ctx.get());
  BN_mod_add(B.get(), kv.get(), gb.get(), G.N.get(), ctx.get());
  B_ = bytes(B.get());
}

SrpServer::~SrpServer() {
  BN_clear_free(v_);
  BN_clear_free(b_);
}

std::optional<Bytes> SrpServer::verify(ByteView rawA, ByteView rawM1) {
  auto &G = group();
  std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)> ctx(BN_CTX_new(), BN_CTX_free);
  Bn A = bn(rawA), r = bn(), S = bn();
  BN_mod(r.get(), A.get(), G.N.get(), ctx.get());
  if (rawM1.size() != 64 || BN_is_zero(r.get()))
    return std::nullopt;

  Bytes Bb = bytes(bn(B_).get(), kLen);
  Bn u = bn(sha512({bytes(A.get(), kLen), Bb}));
  BN_mod_exp(r.get(), v_, u.get(), G.N.get(), ctx.get());
  BN_mod_mul(r.get(), A.get(), r.get(), G.N.get(), ctx.get());
  BN_mod_exp(S.get(), r.get(), b_, G.N.get(), ctx.get());
  Bytes K = sha512({bytes(S.get())});

  Bytes hN = sha512({bytes(G.N.get())}), hg = sha512({bytes(G.g.get())});
  for (size_t i = 0; i < hN.size(); i++)
    hN[i] ^= hg[i];
  Bytes M1 = sha512({hN, sha512({view(user_)}), salt_, bytes(A.get()), B_, K});
  if (CRYPTO_memcmp(M1.data(), rawM1.data(), 64) != 0)
    return std::nullopt;
  K_ = K;
  return sha512({rawA, rawM1, K});
}
