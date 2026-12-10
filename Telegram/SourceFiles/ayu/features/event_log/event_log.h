// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#pragma once

#include "data/data_peer_id.h"

class History;
class PeerData;

namespace EventLog {

// Hooks passive observation of account events into the application. Called
// once from AyuInfra::init().
void Initialize();

// ApiWrap::sendMessageFail hook. errorType is the MTP error type, e.g.
// "USER_IS_BLOCKED".
void ObserveSendFailure(not_null<PeerData*> peer, const QString &errorType);

// True for the synthetic, client-side event log chat.
bool IsLogPeer(not_null<PeerData*> peer);
bool IsLogHistory(not_null<History*> history);

} // namespace EventLog
