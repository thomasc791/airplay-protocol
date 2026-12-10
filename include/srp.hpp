#pragma once

#include "util.hpp"

class SrpServer {
public:
  SrpServer(std::string_view user, std::string_view pin);
  ~SrpServer();

  const Bytes &salt() const { return salt_; }
  const Bytes &pub() const { return B_; }
  const Bytes &key() const { return K_; }
  std::optional<Bytes> verify(ByteView A, ByteView M1);

private:
  std::string user_;
  Bytes salt_, B_, K_;
  struct bignum_st *v_, *b_;
};
