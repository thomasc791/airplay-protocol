#include "session.hpp"

#include "audio_control.hpp"
#include "audio_player.hpp"
#include "audio_stream.hpp"
#include "crypto.hpp"
#include "pairing_manager.hpp"
#include "plist_decoder.hpp"
#include "plist_encoder.hpp"
#include "srp.hpp"
#include "tlv8.hpp"
#include "utils.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <utility>
#include <vector>

constexpr std::string tag = "SessionHandler";

SessionHandler::SessionHandler(
    int client_fd, std::string macAddress, std::string pi,
    const std::shared_ptr<AudioPlayer> &audioPlayer,
    std::shared_ptr<FeatureFlags> featureFlags,
    std::shared_ptr<StatusFlags> statusFlags,
    std::shared_ptr<PairingManager> pairingManager,
    std::shared_ptr<PTPEventHandler> ptpEventHandler,
    std::shared_ptr<PTPGeneralHandler> ptpGeneralHandler)
    : running_{true}, clientID_(client_fd), contentLength_(), CSeq_(),
      bodyBuffer_(nullptr), msg_(nullptr), macAddress_(macAddress), pi_(pi),
      header_{}, featureFlags_(featureFlags), statusFlags_(statusFlags),
      pairingManager_(pairingManager), audioPlayer_(audioPlayer),
      ptpEventHandler_(ptpEventHandler), ptpGeneralHandler_(ptpGeneralHandler) {
  std::cout << "Created RTSP parser, listening to client with ID: " << client_fd
            << std::endl;

  plistEncoder_ = create_plist_encoder();
  plistDecoder_ = create_plist_decoder();
  tlv8Decoder_ = create_tlv8_decoder();
  tlv8Encoder_ = create_tlv8_encoder();
  cryptoHandler_ = create_crypto_handler();
  srpHandler_ = create_srp_handler();
}

SessionHandler::~SessionHandler() {
  free(bodyBuffer_);
  plistEncoder_.reset();
  plistDecoder_.reset();
  srpHandler_.reset();
  cryptoHandler_.reset();
  featureFlags_.reset();
  statusFlags_.reset();
  tlv8Decoder_.reset();
  tlv8Encoder_.reset();
  pairingManager_.reset();
  fairPlayWrapper_.reset();
  timingHandler_.reset();
  eventHandler_.reset();
  audioPlayer_.reset();
  for (auto &s : audioDataStreams_)
    s.reset();
  for (auto &c : audioControlStreams_)
    c.reset();

  log_event(tag, "Deleting handler.");
}

int SessionHandler::set_client(int currentClient) {
  clientID_ = currentClient;
  return 1;
}

int SessionHandler::set_msg(char *tcpMessage, int len) {
  connectionBuffer_.insert(connectionBuffer_.end(), tcpMessage,
                           tcpMessage + len);
  return 1;
}

int SessionHandler::parse_message() {
  u8Vec_t finalResponse;
  reset_state();

  while (true) {
    std::string delimiter = "\r\n\r\n";
    auto header_end =
        std::search(connectionBuffer_.begin(), connectionBuffer_.end(),
                    delimiter.begin(), delimiter.end());

    if (header_end == connectionBuffer_.end())
      break;

    size_t header_length =
        std::distance(connectionBuffer_.begin(), header_end) + 4;
    std::string header_str(connectionBuffer_.begin(),
                           connectionBuffer_.begin() + header_length);

    int content_len = 0;
    size_t pos = header_str.find("Content-Length:");
    if (pos != std::string::npos) {
      sscanf(header_str.c_str() + pos, "Content-Length: %d\r\n", &content_len);
    }

    size_t total_length = header_length + (content_len > 0 ? content_len : 0);
    if (connectionBuffer_.size() < total_length)
      break;

    msg_ = (char *)header_str.c_str();
    messageLength_ = header_length;
    contentLength_ = content_len;

    get_cseq();
    get_req();
    get_req_type();
    get_title();

    if (contentLength_ > 0) {
      bodyVec_ = u8Vec_t(connectionBuffer_.begin() + header_length,
                         connectionBuffer_.begin() + total_length);
      body_ = (char *)bodyVec_.data();
    } else {
      bodyVec_.clear();
      body_ = nullptr;
    }

    std::cout << request_ << std::endl;
    // std::cout << chars_to_hex_c((const uint8_t *)body_, contentLength_)
    //           << std::endl;

    if ("/info RTSP/1.0" == title_) {
      rtsp_get_info();
    } else if ("/pair-setup RTSP/1.0" == title_) {
      rtsp_post_pair_setup();
    } else if ("/pair-verify RTSP/1.0" == title_) {
      rtsp_post_pair_verify();
    } else if ("/fp-setup RTSP/1.0" == title_) {
      rtsp_post_fp_setup();
    } else if ("/feedback RTSP/1.0" == title_) {
      rtsp_post_feedback();
    } else if ("/command RTSP/1.0" == title_) {
      rtsp_post_commands();
    } else if ("/audioMode RTSP/1.0" == title_) {
      rtsp_post_audiomode();
    } else if ("SETUP" == requestType_) {
      rtsp_setup();
    } else if ("TEARDOWN" == requestType_) {
      rtsp_teardown();
    } else if ("RECORD" == requestType_) {
      rtsp_record();
    } else if ("GET_PARAMETER" == requestType_) {
      rtsp_get_parameter();
    } else if ("SET_PARAMETER" == requestType_) {
      rtsp_empty_message();
    } else if ("SETPEERS" == requestType_) {
      rtsp_set_peers();
    } else if ("FLUSHBUFFERED" == requestType_) {
      rtsp_flush_buffered();
    } else if ("SETRATEANCHORTIME" == requestType_) {
      rtsp_set_rate_anchortime();
    } else {
      rtsp_empty_message();
    }

    std::string headStr(header_);
    finalResponse.insert(finalResponse.end(), headStr.begin(), headStr.end());
    finalResponse.insert(finalResponse.end(), sendBody_.begin(),
                         sendBody_.end());

    connectionBuffer_.erase(connectionBuffer_.begin(),
                            connectionBuffer_.begin() + total_length);
  }

  sendBody_ = finalResponse;
  messageLength_ = 0;

  return 1;
}

u8Vec_t SessionHandler::get_response() { return sendBody_; }

int SessionHandler::reset_state() {
  CSeq_ = -1;
  contentLength_ = -1;

  return 1;
}

u8Vec_t SessionHandler::create_plist() {
  using V = PlistEncoder::Value;

  auto plist = plistEncoder_->serialize(V::dict({
      {"deviceID", V::string(macAddress_)},
      {"features", V::uint(featureFlags_->get_raw())},
      {"model", V::string("AudioAccessory6,1")},
      {"gcgl", V::string("0")},
      {"nameIsFactoryDefault", V::boolean(false)},
      {"pi", V::string(pi_)},
      {"pk", V::data(cryptoHandler_->get_public_key())},
      {"protocolVersion", V::string("1.1")},
      {"password", V::boolean(true)},
      {"sourceVersion", V::string("366.0")},
      {"statusFlags", V::uint(statusFlags_->get_raw())},
      {"audioFormats", V::array({V::dict({
                           {"type", V::uint(96)},
                           {"audioInputFormats", V::uint(0x40000)},
                           {"audioOutputFormats", V::uint(0x40000)},
                       })})},
  }));
  return plist;
}

int SessionHandler::rtsp_get_info() {
  u8Vec_t plist = create_plist();

  int header_len =
      create_header("application/x-apple-binary-plist", plist.size());

  sendHeaderLen_ = header_len;
  sendBody_ = plist;

  return 1;
}

int SessionHandler::rtsp_post_pair_setup() {
  tlv8Decoder_->reinterpret_message((const char *)body_, contentLength_);
  tlv8Decoder_->decode();
  auto tlv8State = tlv8Decoder_->read_message(TLV8_STATE);

  int err = 0;

  if (tlv8State.size() != 1) {
    err = -1;
    std::cerr << "Method size is not correct." << std::endl;
    rtsp_post_pair_error();

    return err;
  }

  u8Vec_t body;
  uint8_t currentState = tlv8Decoder_->read_message(TLV8_STATE)[0];

  switch (currentState) {

  case 0x01:
    err = pair_setup_m2();

    break;
  case 0x03:
    err = pair_setup_m4();

    break;
  case 0x05:
    err = pair_setup_m5();
    err = pair_setup_m6();

    break;
  }

  if (err <= 0) {
    std::cout << "Encountered Error, sending error message" << std::endl;
    rtsp_post_pair_error();
    return -1;
  }

  body = tlv8Encoder_->get_body();

  int header_len = create_header("application/octet-stream", body.size());

  sendHeaderLen_ = header_len;
  sendBody_ = body;

  if (err <= 0) {
    std::cerr << "Could not send message." << std::endl;
    return -1;
  }

  return 1;
};

int SessionHandler::pair_setup_m2() {
  std::vector<std::pair<TLV8Type_t, u8Vec_t>> messageMap = {
      {TLV8_STATE, {0x02}},
      {TLV8_SALT, srpHandler_->get_salt()},
      {TLV8_PK, srpHandler_->get_public_key()}};

  int err = tlv8Encoder_->set_map(messageMap);
  err = tlv8Encoder_->encode();

  if (err <= 0) {
    std::cerr << "Error encoding M2 message." << std::endl;
    return -1;
  }
  return 1;
}

int SessionHandler::pair_setup_m4() {
  int err = srpHandler_->set_A(tlv8Decoder_->read_message(TLV8_PK));
  err = srpHandler_->set_M1(tlv8Decoder_->read_message(TLV8_PROOF));
  if (err <= 0) {
    rtsp_post_pair_error();
    throw std::runtime_error("Error setting BigNum values");
  }

  srpHandler_->client_proof();
  if (!srpHandler_->validate_M1()) {
    std::cout << "Error: M1 server and M1 client are not the same" << std::endl;
    rtsp_post_pair_error();

    return -1;
  }

  err = srpHandler_->create_M2();
  if (err <= 0) {
    rtsp_post_pair_error();
    return err;
  }

  std::vector<std::pair<TLV8Type_t, u8Vec_t>> messageMap = {
      {TLV8_STATE, {0x04}},
      // {TLV8_PK, srpHandler_->get_public_key()},
      {TLV8_PROOF, srpHandler_->get_proof()},
  };

  err = tlv8Encoder_->set_map(messageMap);
  err = tlv8Encoder_->encode();

  if (err <= 0) {
    std::cerr << "Error encoding SRP M2 message." << std::endl;
    rtsp_post_pair_error();
    return err;
  }

  cryptoHandler_->set_session_key(srpHandler_->get_session_key());

  return err;
}

int SessionHandler::pair_setup_m5() {
  int err;
  u8Vec_t hkdfKey =
      hkdf_sha512("Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info",
                  cryptoHandler_->get_shared_key());
  if (hkdfKey.size() != 32)
    err = -1;

  cryptoHandler_->set_encrypt_key(hkdfKey);

  err = cryptoHandler_->set_nonce("PS-Msg05");

  auto [cipher, authtag] =
      get_cipher_tag(tlv8Decoder_->read_message(TLV8_ENCRYPTED_DATA));
  u8Vec_t blob = cryptoHandler_->chacha_decrypt(
      cipher, cryptoHandler_->get_nonce(), authtag);

  tlv8Decoder_->set_sub_message(blob);
  tlv8Decoder_->decode_sub();

  hkdfKey = hkdf_sha512("Pair-Setup-Controller-Sign-Salt",
                        "Pair-Setup-Controller-Sign-Info",
                        cryptoHandler_->get_shared_key());

  u8Vec_t messageInfo;
  auto id = tlv8Decoder_->read_sub_message(TLV8_IDENTIFIER);
  auto pubKey = tlv8Decoder_->read_sub_message(TLV8_PK);

  messageInfo.insert(messageInfo.end(), hkdfKey.begin(), hkdfKey.end());
  messageInfo.insert(messageInfo.end(), id.begin(), id.end());
  messageInfo.insert(messageInfo.end(), pubKey.begin(), pubKey.end());

  int ok = cryptoHandler_->signature_verification(
      messageInfo, pubKey, tlv8Decoder_->read_sub_message(TLV8_SIGNATURE));

  if (ok != 1) {
    std::cerr << "M5 Verification not OK. Quitting." << std::endl;
    rtsp_post_pair_error();

    return -1;
  }

  pairingManager_->add_paired_device({
      tlv8Decoder_->read_sub_message(TLV8_IDENTIFIER),
      tlv8Decoder_->read_sub_message(TLV8_PK),
  });

  return err;
}

int SessionHandler::pair_setup_m6() {
  int err;
  auto hkdfKey = hkdf_sha512("Pair-Setup-Accessory-Sign-Salt",
                             "Pair-Setup-Accessory-Sign-Info",
                             cryptoHandler_->get_shared_key());
  if (hkdfKey.size() != 32)
    err = -1;

  err = cryptoHandler_->set_accessory_x(hkdfKey);
  err = cryptoHandler_->set_signature(cryptoHandler_->get_accessory_x(),
                                      cryptoHandler_->get_identifier(),
                                      cryptoHandler_->get_public_key());

  std::vector<std::pair<TLV8Type_t, u8Vec_t>> subMessageMap = {
      {TLV8_IDENTIFIER, cryptoHandler_->get_identifier()},
      {TLV8_PK, cryptoHandler_->get_public_key()},
      {TLV8_SIGNATURE, cryptoHandler_->get_signature()},
  };

  tlv8Encoder_->set_map(subMessageMap);
  tlv8Encoder_->encode();

  err = cryptoHandler_->set_nonce("PS-Msg06");

  auto subEncryptedSubmessage =
      cryptoHandler_->chacha_encrypt(tlv8Encoder_->get_body());

  std::vector<std::pair<TLV8Type_t, u8Vec_t>> messageMap = {
      {TLV8_STATE, {0x06}},
      {TLV8_ENCRYPTED_DATA, subEncryptedSubmessage},
  };

  tlv8Encoder_->set_map(messageMap);
  tlv8Encoder_->encode();

  return err;
}

int SessionHandler::rtsp_post_pair_verify() {
  tlv8Decoder_->reinterpret_message((const char *)body_, contentLength_);
  tlv8Decoder_->decode();
  auto tlv8State = tlv8Decoder_->read_message(TLV8_STATE);

  int err = 0;

  if (tlv8State.size() != 1) {
    err = -1;
    std::cerr << "Method size is not correct." << std::endl;
    rtsp_post_pair_error();

    return err;
  }

  u8Vec_t body;
  uint8_t currentState = tlv8Decoder_->read_message(TLV8_STATE)[0];

  switch (currentState) {

  case 0x01:

    // rtsp_post_pair_error();
    err = pair_verify_m2();
    if (err <= 0)
      std::cout << "Error generating Pair-Verify M2" << std::endl;

    break;
  case 0x03:
    err = pair_verify_m3();
    if (err <= 0) {
      std::cerr << "Error during verification of M3 message" << std::endl;
      break;
    }

    err = pair_verify_m4();

    verified_ = true;
    break;
  }

  if (err <= 0) {
    std::cout << "Encountered Error, sending error message" << std::endl;
    rtsp_post_pair_error();
    return 0;
  }

  body = tlv8Encoder_->get_body();

  int header_len = create_header("application/octet-stream", body.size());

  sendHeaderLen_ = header_len;
  sendBody_ = body;

  if (err <= 0) {
    std::cerr << "Could not send message." << std::endl;
    return -1;
  }

  return 1;
};

int SessionHandler::pair_verify_m2() {
  cryptoHandler_->generate_ephemeral_key();
  cryptoHandler_->set_client_ephemeral_pub(tlv8Decoder_->read_message(TLV8_PK));
  cryptoHandler_->calculate_shared_key();

  cryptoHandler_->set_signature(cryptoHandler_->get_ephemeral_key(),
                                cryptoHandler_->get_identifier(),
                                cryptoHandler_->get_client_ephemeral_key());

  cryptoHandler_->set_encrypt_key(cryptoHandler_->get_shared_key());

  auto hkdfKey =
      hkdf_sha512("Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info",
                  cryptoHandler_->get_shared_key());

  cryptoHandler_->set_encrypt_key(hkdfKey);

  std::vector<std::pair<TLV8Type_t, u8Vec_t>> subMessageMap = {
      {TLV8_IDENTIFIER, cryptoHandler_->get_identifier()},
      {TLV8_SIGNATURE, cryptoHandler_->get_signature()},
  };

  tlv8Encoder_->set_map(subMessageMap);
  tlv8Encoder_->encode();

  cryptoHandler_->set_nonce("PV-Msg02");

  auto encryptedSubMessage =
      cryptoHandler_->chacha_encrypt(tlv8Encoder_->get_body());

  std::vector<std::pair<TLV8Type_t, u8Vec_t>> messageMap = {
      {TLV8_STATE, {0x02}},
      {TLV8_PK, cryptoHandler_->get_ephemeral_key()},
      {TLV8_ENCRYPTED_DATA, encryptedSubMessage},
  };

  tlv8Encoder_->set_map(messageMap);
  tlv8Encoder_->encode();

  return 1;
}

int SessionHandler::pair_verify_m3() {
  int err = cryptoHandler_->set_nonce("PV-Msg03");
  auto [cipher, authtag] =
      get_cipher_tag(tlv8Decoder_->read_message(TLV8_ENCRYPTED_DATA));

  auto decryptBlob = cryptoHandler_->chacha_decrypt(
      cipher, cryptoHandler_->get_nonce(), authtag);
  tlv8Decoder_->set_sub_message(decryptBlob);
  tlv8Decoder_->decode_sub();

  auto [exists, pubKey] = pairingManager_->get_device_key(
      tlv8Decoder_->read_sub_message(TLV8_IDENTIFIER));

  if (!exists) {
    std::cerr << "Connecting device does not exist yet. Returning error."
              << std::endl;
    return -1;
  }

  u8Vec_t messageInfo;
  auto clientEph = cryptoHandler_->get_client_ephemeral_key();
  auto id = tlv8Decoder_->read_sub_message(TLV8_IDENTIFIER);
  auto serverEph = cryptoHandler_->get_ephemeral_key();

  messageInfo.insert(messageInfo.end(), clientEph.begin(), clientEph.end());
  messageInfo.insert(messageInfo.end(), id.begin(), id.end());
  messageInfo.insert(messageInfo.end(), serverEph.begin(), serverEph.end());

  err = cryptoHandler_->signature_verification(
      messageInfo, pubKey, tlv8Decoder_->read_sub_message(TLV8_SIGNATURE));

  if (err <= 0) {
    std::cerr << "Error verifying client ephemeral key" << std::endl;
    return err;
  }

  return err;
}

int SessionHandler::pair_verify_m4() {
  std::vector<std::pair<TLV8Type_t, u8Vec_t>> messageMap = {
      {TLV8_STATE, {0x04}}};

  tlv8Encoder_->set_map(messageMap);
  tlv8Encoder_->encode();

  return 1;
}

int SessionHandler::rtsp_post_fp_setup() {
  if (!fairPlayWrapper_)
    fairPlayWrapper_ = create_fp_wrapper();

  u8Vec_t fpBody(reinterpret_cast<const uint8_t *>(body_),
                 reinterpret_cast<const uint8_t *>(body_) + contentLength_);

  u8Vec_t body;
  u8Vec_t vecBody(reinterpret_cast<const char *>(body_) + 4,
                  reinterpret_cast<const char *>(body_) + contentLength_);

  auto fpVersion = vecBody[0];
  if (0x03 != fpVersion) {
    return 0;
  }

  auto fpState = vecBody[2];
  auto fpMode = vecBody[10];

  switch (fpState) {
  case (0x01):
    fairPlayWrapper_->set_mode(fpMode);
    body = fp3_setup_m2();
    break;
  case (0x03):
    fp3_setup_m3();
    body = fp3_setup_m4();
    break;
  }

  int header_len = create_header("application/octet-stream", body.size());

  sendHeaderLen_ = header_len;
  sendBody_ = body;

  return 1;
}

int SessionHandler::rtsp_setup() {
  u8Vec_t body;
  auto dictionary = plistDecoder_->decode(body_, contentLength_).dictVal;

  if (!dictionary.contains("streams")) {
    body = rtsp_setup_event_timing(dictionary);
  } else {
    body = rtsp_setup_media_stream(dictionary);
  }

  int header_len =
      create_header("application/x-apple-binary-plist", body.size());

  sendHeaderLen_ = header_len;
  sendBody_ = body;

  return 1;
}

u8Vec_t SessionHandler::rtsp_setup_event_timing(pwVal::Dict dictionary) {
  using V = PlistEncoder::Value;

  timingHandler_ = create_timing_handler();
  eventHandler_ = create_event_handler();

  timingHandler_->start();
  eventHandler_->start();

  for (auto &e : dictionary) {
    std::cout << e.first << std::endl;
    std::cout << e.second.stringVal << std::endl;
  }

  auto peerInfo = dictionary["timingPeerInfo"].dictVal;
  PeerInfo peer;

  for (const auto &e : peerInfo) {
    std::cout << e.first << std::endl;
  }

  peer.id = peerInfo["ID"].stringVal;
  peer.clockId = peerInfo["ClockID"].uintVal;
  peer.portMatchOverride =
      peerInfo["SupportsClockPortMatchingOverride"].uintVal;

  auto addressesArray = peerInfo["Addresses"].arrayVal;
  std::set<AddrKey> addresses;
  for (const auto &e : addressesArray) {
    auto addr = key_from_string(e.stringVal.c_str());
    if (!addr) {
      continue;
    }

    addresses.insert(addr.value());
  }
  peer.addrs = addresses;

  std::cout << "ID: " << peer.id << std::endl;
  std::cout << "Clock id:" << peer.clockId.value() << std::endl;
  ptpEventHandler_->set_peers(peer);
  ptpGeneralHandler_->set_peers(peer);

  // Tell the sender which addresses our PTP clock lives on, so it includes us
  // in the timing group (shairport-sync does the same).
  V::Array ourAddrs;
  for (const auto &a : ptp_local_addresses())
    ourAddrs.push_back(V::string(a));
  std::string ourId =
      ourAddrs.empty() ? macAddress_ : ourAddrs.front().stringVal;

  std::vector<uint8_t> bplistPayload = plistEncoder_->serialize(
      V::dict({{"timingPort", pwVal::uint(timingHandler_->get_port())},
               {"eventPort", pwVal::uint(eventHandler_->get_port())},
               {"timingPeerInfo", V::dict({{"Addresses", V::array(ourAddrs)},
                                           {"ID", V::string(ourId)}})}}));

  return bplistPayload;
}

u8Vec_t SessionHandler::rtsp_setup_media_stream(pwVal::Dict dictionary) {
  u8Vec_t body = {};

  auto streams = dictionary["streams"];
  auto incomingStreamDict = streams.arrayVal[0].dictVal;

  auto streamType = incomingStreamDict["type"].uintVal;

  AudioSetup setup(incomingStreamDict);

  for (auto &e : incomingStreamDict) {
    std::cout << e.first << std::endl;
    if (e.first == "audioFormat")
      std::cout << e.second.uintVal << std::endl;
  }

  std::cout << "Type: " << streamType << std::endl;

  if (streamType == 130) {
    body = rtsp_setup_control_stream(std::move(setup));
  } else if (streamType == 96 || incomingStreamDict.contains("ekey")) {
    body = rtsp_setup_streams(incomingStreamDict, std::move(setup),
                              Protocol::UDP, Protocol::UDP);
  } else if (streamType == 103 || incomingStreamDict.contains("shk")) {
    body = rtsp_setup_streams(incomingStreamDict, std::move(setup),
                              Protocol::TCP, Protocol::UDP);
  }

  return body;
}

u8Vec_t SessionHandler::rtsp_setup_control_stream(AudioSetup setup) {

  auto id = get_stream_id();
  std::cout << "STREAMID: " << id << std::endl;

  int indexControl = available_stream(audioControlStreams_);
  if (indexControl == -1) {
    std::cerr << "Maximum concurrent streams reached!" << std::endl;
    return {};
  }

  pwVal::Dict streamDict({
      {"type", pwVal::uint(setup.type)},
  });

  auto &audioControl =
      audioControlStreams_[indexControl].create(Protocol::UDP, id);
  streamDict.emplace("controlPort", pwVal::uint(audioControl->get_port()));
  streamDict.emplace("streamID", pwVal::uint(id));

  std::cout << "Created stream with ID: " << id << std::endl;

  pwVal::Array streamsArray;
  streamsArray.push_back(pwVal::dict(streamDict));

  pwVal::Dict rootDict;
  rootDict.emplace("streams", pwVal::array(streamsArray));

  return plistEncoder_->serialize(pwVal::dict(rootDict));
}

u8Vec_t SessionHandler::rtsp_setup_streams(pwVal::Dict incomingStreamDict,
                                           AudioSetup setup, Protocol dataProto,
                                           Protocol controlProto) {
  auto id = get_stream_id();

  int indexData = available_stream(audioDataStreams_);
  int indexControl = available_stream(audioControlStreams_);
  if (indexData == -1 || indexControl == -1) {
    std::cerr << "Maximum concurrent streams reached!" << std::endl;
  }

  u8Vec_t shk = incomingStreamDict["shk"].dataVal;

  audioPlayer_->set_latency_max(setup.latencyMax);

  audioPlayer_->reset();

  auto &audioData = audioDataStreams_[indexData].create(
      audioPlayer_, id, setup.audioFormat, shk, dataProto);
  auto &audioControl =
      audioControlStreams_[indexControl].create(controlProto, id, audioPlayer_);

  pwVal::Dict streamDict(
      {{"type", pwVal::uint(setup.type)},
       {"streamID", pwVal::uint(id)},
       {"dataPort", pwVal::uint(audioData->get_port())},
       {"audioBufferSize", pwVal::uint(0x400000)},
       {"controlPort", pwVal::uint(audioControl->get_port())}});

  pwVal::Array streamsArray;
  streamsArray.push_back(pwVal::dict(streamDict));

  pwVal::Dict rootDict;
  rootDict.emplace("streams", pwVal::array(streamsArray));

  return plistEncoder_->serialize(pwVal::dict(rootDict));
}

int SessionHandler::rtsp_teardown() {
  u8Vec_t body;
  auto dictionary = plistDecoder_->decode(body_, contentLength_).dictVal;

  log_event(std::to_string(clientID_), "TEARDOWN");

  bool tearDownAudio = false;

  if (dictionary.contains("streams")) {
    auto streams = dictionary["streams"];
    for (auto &stream : streams.arrayVal) {
      tearDownAudio |= rtsp_new_stream(stream.dictVal);
    }

    if (tearDownAudio) {
      audioPlayer_->reset();
    }

    rtsp_empty_message();

    return 1;
  }
  rtsp_empty_message();
  running_ = false;

  return 1;
}

bool SessionHandler::rtsp_new_stream(PlistEncoder::Value::Dict dictionary) {
  uint64_t currentID = dictionary["streamID"].uintVal;
  uint64_t type = dictionary["type"].uintVal;

  int indexAudio = -1;
  int indexControl = -1;

  bool tearDownAudio = false;

  switch (type) {
  case 130:
    indexControl = get_key(audioControlStreams_, currentID);
    if (indexControl == -1) {
      std::cerr << "Could not find control stream: " << currentID << "!"
                << std::endl;
      break;
    }
    audioControlStreams_[indexControl].reset();

    break;
  case 103:
    indexAudio = get_key(audioDataStreams_, currentID);
    indexControl = get_key(audioControlStreams_, currentID);
    if (indexAudio == -1 || indexControl == -1) {
      std::cerr << "Could not find stream: " << currentID << "!" << std::endl;
      break;
    }

    audioDataStreams_[indexAudio].reset();
    audioControlStreams_[indexControl].reset();

    tearDownAudio = true;
    break;
  }

  return tearDownAudio;
}

int SessionHandler::rtsp_record() {
  u8Vec_t body = {};

  int header_len = snprintf(header_, sizeof(header_),
                            "RTSP/1.0 200 OK\r\n"
                            "CSeq: %d\r\n"
                            "Audio-Latency: 0\r\n"
                            "Server: AirTunes/366.0\r\n"
                            "Content-Length: 0\r\n\r\n",
                            CSeq_);

  sendHeaderLen_ = header_len;
  sendBody_ = body;

  return 1;
}

int SessionHandler::rtsp_post_feedback() { return rtsp_empty_message(); }
int SessionHandler::rtsp_post_audiomode() { return rtsp_empty_message(); }
int SessionHandler::rtsp_set_peers() {
  auto peers = plistDecoder_->decode(body_, contentLength_).arrayVal;

  for (const auto &e : peers) {
    std::cout << e.stringVal << std::endl;
  }

  return rtsp_empty_message();
}

int SessionHandler::rtsp_set_rate_anchortime() {
  auto dictionary = plistDecoder_->decode(body_, contentLength_).dictVal;

  if (!dictionary.contains("rate")) {
    return rtsp_empty_message();
  }

  auto rate = dictionary["rate"].uintVal;
  log_event("ANCHORRATE", std::to_string(rate));

  for (auto e : dictionary) {
    std::cout << e.first << std::endl;
  }

  // Anchor: master-clock time networkTime corresponds to RTP frame rtpTime.
  if (dictionary.contains("networkTimeSecs")) {
    auto ctx = ptpEventHandler_->context();
    int64_t masterNs =
        ptp_network_time_to_ns(dictionary["networkTimeSecs"].uintVal,
                               dictionary["networkTimeFrac"].uintVal);
    uint64_t timeline = dictionary["networkTimeTimelineID"].uintVal;
    uint64_t rtpTime = dictionary["rtpTime"].uintVal;

    if (timeline != ctx->timeline_id())
      log_event("ANCHOR", "Timeline mismatch: anchor " +
                              std::to_string(timeline) + ", PTP " +
                              std::to_string(ctx->timeline_id()));

    if (auto localNs = ctx->master_to_local_ns(masterNs)) {
      int64_t inMs = (*localNs - ptp_local_now_ns()) / 1'000'000;
      log_event("ANCHOR", "rtpTime " + std::to_string(rtpTime) + " plays in " +
                              std::to_string(inMs) + " ms");
      if (rate == 1)
        audioPlayer_->set_anchor(uint32_t(rtpTime), masterNs);
    } else {
      log_event("ANCHOR", "PTP not locked yet, cannot place anchor");
    }
  }

  switch (rate) {

  case 0x0:
    audioPlayer_->pause();
    break;
  case 0x1:
    audioPlayer_->resume();
    break;
  }

  return rtsp_empty_message();
}

int SessionHandler::rtsp_flush_buffered() {
  auto dictionary = plistDecoder_->decode(body_, contentLength_).dictVal;

  flushUntilSeq_ = dictionary["flushUntilSeq"].uintVal;
  flushUntilTS_ = dictionary["flushUntilTS"].uintVal;

  audioPlayer_->flush(flushUntilSeq_);
  return rtsp_empty_message();
}

int SessionHandler::rtsp_post_commands() { return rtsp_empty_message(); }

int SessionHandler::rtsp_get_parameter() {
  std::string volume = "volume: 0.000000\r\n";
  u8Vec_t body(volume.begin(), volume.end());

  int header_len = create_header("text/parameters", body.size());

  sendHeaderLen_ = header_len;
  sendBody_ = body;

  return 1;
}

int SessionHandler::rtsp_empty_message() {
  u8Vec_t body = {};

  int header_len = create_header();

  sendHeaderLen_ = header_len;
  sendBody_ = body;

  return 1;
}

u8Vec_t SessionHandler::fp3_setup_m2() {
  return fairPlayWrapper_->get_reply_message();
}

u8Vec_t SessionHandler::fp3_setup_m3() {
  fairPlayWrapper_->set_key_msg(body_);

  return {};
}

u8Vec_t SessionHandler::fp3_setup_m4() {
  u8Vec_t body;
  auto fpReplyHeader = fairPlayWrapper_->get_reply_header();
  body.insert(body.begin(), fpReplyHeader.begin(), fpReplyHeader.end());
  body.insert(body.begin() + 12, &body_[144], &body_[164]);

  return body;
}

int SessionHandler::rtsp_post_pair_error() {
  u8Vec_t tlv = {0x06, 0x01, 0x02,  // State = M2
                 0x07, 0x01, 0x02}; // Error = Authentication

  int header_len = create_header("application/octet-stream", sizeof(tlv));

  sendHeaderLen_ = header_len;
  sendBody_ = tlv;

  return 1;
}

int SessionHandler::get_cseq() {
  const char *cseq = strstr(msg_, "CSeq:");

  if (!cseq)
    return -1;

  sscanf(cseq, "CSeq: %d", &CSeq_);
  return 1;
}

int SessionHandler::get_content_length() {
  const char *len = strstr(msg_, "Content-Length:");

  if (!len)
    return -1;

  sscanf(len, "Content-Length: %d", &contentLength_);

  return 1;
}

int SessionHandler::get_req() {
  const char *request = strstr(msg_, "\r\n");
  if (!request)
    return -1;

  request_ = std::string((const char *)msg_, request);

  return 1;
}

int SessionHandler::get_req_type() {
  std::string::size_type n = request_.find(" ");
  if (std::string::npos == n)
    return -1;

  requestType_ = std::string(request_.begin(), request_.begin() + n);
  return 1;
}

int SessionHandler::get_title() {
  std::string::size_type n = request_.find("/");
  if (std::string::npos == n)
    return -1;

  title_ = std::string(request_.begin() + n, request_.end());
  return 1;
}

int SessionHandler::get_body() {
  body_ = strstr(msg_, "\r\n\r\n");
  if (!body_)
    return -1;
  body_ += 4;

  size_t headerLength = body_ - msg_;
  int bodyRead = messageLength_ - headerLength;
  int remaining = contentLength_ - bodyRead;

  std::string msgHeader(msg_, headerLength);

  if (remaining < 0)
    return -1;

  if (contentLength_ > MAX_MSG_BUFFER_SIZE) {
    bodyBuffer_ = (char *)malloc(contentLength_);

    memcpy(bodyBuffer_, body_, bodyRead);
    int receivedSize =
        recv(clientID_, bodyBuffer_ + bodyRead, remaining, MSG_WAITALL);
    bodyBuffer_[contentLength_] = '\0';
    body_ = bodyBuffer_;

    remaining -= receivedSize;
  } else if (remaining > 0) {
    int receivedSize =
        recv(clientID_, body_ + bodyRead, remaining, MSG_WAITALL);
    remaining -= receivedSize;
    bodyRead += receivedSize;
  }
  return 1;
}

u8Vec_t SessionHandler::get_shared_key() {
  return cryptoHandler_->get_shared_key();
}

int SessionHandler::create_header(std::string applicationType,
                                  size_t plistSize) {
  return snprintf(header_, sizeof(header_),
                  "RTSP/1.0 200 OK\r\n"
                  "CSeq: %d\r\n"
                  "Server: AirTunes/366.0\r\n"
                  "Content-Type: %s\r\n"
                  "Content-Length: %d\r\n"
                  "\r\n",
                  CSeq_, applicationType.c_str(), (int)plistSize);
}

int SessionHandler::create_header() {
  return snprintf(header_, sizeof(header_),
                  "RTSP/1.0 200 OK\r\n"
                  "CSeq: %d\r\n"
                  "Server: AirTunes/366.0\r\n"
                  "Content-Length: 0\r\n"
                  "\r\n",
                  CSeq_);
}

std::shared_ptr<SessionHandler>
create_rtsp_parser(int clientID, std::string macAddress, std::string pi,
                   const std::shared_ptr<AudioPlayer> &audioPlayer,
                   std::shared_ptr<FeatureFlags> featureFlags,
                   std::shared_ptr<StatusFlags> statusFlags,
                   std::shared_ptr<PairingManager> pairingManager,
                   std::shared_ptr<PTPEventHandler> ptpEventHandler,
                   std::shared_ptr<PTPGeneralHandler> ptpGeneralHandler) {
  return std::make_shared<SessionHandler>(
      clientID, macAddress, pi, audioPlayer, featureFlags, statusFlags,
      pairingManager, ptpEventHandler, ptpGeneralHandler);
}
