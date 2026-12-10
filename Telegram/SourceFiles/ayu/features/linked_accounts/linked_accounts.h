// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#pragma once

#include "data/data_peer_id.h"

#include <QtGui/QColor>

#include <memory>

namespace Api {
struct MessageToSend;
struct SendAction;
} // namespace Api

namespace Ui {
struct PreparedList;
} // namespace Ui

struct SendingAlbum;
enum class SendMediaType;

namespace Main {
class Session;
} // namespace Main

class History;
class PeerData;

namespace LinkedAccounts {

// Hooks the linked-account mirror into the application. Called once from
// AyuInfra::init().
void Initialize();

// True for a synthetic peer / history that mirrors a chat of another account.
bool IsLinkedPeer(not_null<PeerData*> peer);
bool IsLinkedHistory(not_null<History*> history);

// Link the source account's chat into the owner account as a local, mirrored
// chat. Both sessions must belong to logged-in accounts of this client.
bool LinkTo(
	not_null<Main::Session*> owner,
	not_null<Main::Session*> source,
	not_null<PeerData*> peer);
bool UnlinkFrom(
	not_null<Main::Session*> owner,
	not_null<Main::Session*> source,
	not_null<PeerData*> peer);
bool IsLinkedTo(
	not_null<Main::Session*> owner,
	not_null<Main::Session*> source,
	not_null<PeerData*> peer);

// Removes the link that created this synthetic peer.
void UnlinkFake(not_null<PeerData*> fakePeer);

// ApiWrap::sendMessage hook. Returns true when the message was routed through
// the linked source account.
bool TrySend(Api::MessageToSend &message);

// ApiWrap::sendFiles hook. Uploads the files through the source account.
void ForwardFiles(
	Ui::PreparedList &&list,
	SendMediaType type,
	std::shared_ptr<SendingAlbum> album,
	const Api::SendAction &action);

// Background tint for a linked chat row in the dialogs list.
QColor RowTint(bool active, bool selected);

} // namespace LinkedAccounts
