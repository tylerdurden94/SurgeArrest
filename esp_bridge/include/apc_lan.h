#pragma once

#include <Arduino.h>
#include <WebServer.h>
#include <stdint.h>
#include "apc_delivery.h"
#include "apc_read.h"
#include "apc_diagnostics.h"

class ApcLan {
 public:
  void begin();
  bool provision(const String& ip, uint32_t keyId, const String& lanKey,
                 const String& apiToken);
  bool authorized(WebServer& server) const;
  bool configured() const { return configured_; }
  void tick();
  void handleKeyExchange(WebServer& server);
  void handleCommands(WebServer& server);
  void handleDatapoint(WebServer& server);
  void handleApi(WebServer& server);
  String infoJson() const;
  String statusJson() const;

 private:
  bool fromStrip(WebServer& server) const;
  bool registerLocal(bool fresh);
  bool queue(const String& name, uint8_t value);
  bool encryptAndSign(const String& plain, String& enc, String& sign);
  bool decryptAndVerify(const String& body, String& plain);
  int nextOperation(uint32_t now, bool& write) const;
  int continuationStatus(uint32_t now);
  int acceptWriteAck(uint32_t now, uint32_t id, int status);
  void deferTraffic(uint32_t milliseconds);
  void readRejected(uint32_t id, int status);
  void requestRead(int index, uint32_t generation);
  void refreshStates();
  void derive(uint8_t suffix, bool appDirection, uint8_t output[32]) const;
  void clearSession();
  void captureIncident(ApcDiagnostics::Reason reason);
  void resume();
  ApcProtocolSnapshot protocolSnapshot() const;
  String diagnosticsJson(const ApcTraceSnapshot& trace, uint32_t after, uint32_t limit) const;

  ApcDiagnostics diagnostics_;
  ApcPause pause_;
  bool incidentAvailable_ = false;
  bool haveNetworkState_ = false;
  bool lastNetworkConnected_ = false;
  uint32_t lastHeapSampleMs_ = 0;
  uint32_t freeHeapSample_ = 0;

  bool configured_ = false;
  bool sessionReady_ = false;
  bool sessionHasTraffic_ = false;
  bool continuationPending_ = false;
  String stripIp_;
  String lanKey_;
  String apiToken_;
  uint32_t keyId_ = 0;
  String random1_, random2_, time1_, time2_;
  uint8_t appSignKey_[32] = {};
  uint8_t appCryptoKey_[32] = {};
  uint8_t appIv_[16] = {};
  uint8_t devSignKey_[32] = {};
  uint8_t devCryptoKey_[32] = {};
  uint8_t devIv_[16] = {};
  uint32_t sequence_ = 1;
  ApcDelivery deliveries_[6];
  uint32_t nextRequestId_ = 1;
  uint32_t nextReadId_ = 1;
  ApcRead reads_[6];
  int8_t values_[6] = {-1, -1, -1, -1, -1, -1};
  uint32_t valueAt_[6] = {};
  uint32_t lastRegisterMs_ = 0;
  uint32_t lastFreshRegisterMs_ = 0;
  uint32_t continuationAt_ = 0;
  uint32_t deferredAt_ = 0;
  uint32_t deferMs_ = 0;
  uint32_t lastCallbackMs_ = 0;
  uint32_t lastRefreshMs_ = 0;
  uint32_t keyExchanges_ = 0;
  uint32_t callbackErrors_ = 0;
  int lastRegisterStatus_ = 0;
  String lastError_;
  bool notifyDue_ = false;
  bool freshRegistration_ = true;
};
