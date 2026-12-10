// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/features/linked_accounts/linked_accounts.h"

#include "ayu/ayu_settings.h"
#include "base/weak_ptr.h"
#include "ayu/libs/json.hpp"
#include "ayu/libs/json_ext.hpp"
#include "api/api_common.h"
#include "api/api_text_entities.h"
#include "apiwrap.h"
#include "core/application.h"
#include "data/data_changes.h"
#include "data/data_chat.h"
#include "data/data_media_types.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "data/data_thread.h"
#include "data/data_types.h"
#include "data/data_user.h"
#include "dialogs/dialogs_key.h"
#include "history/history.h"
#include "history/history_item.h"
#include "lang_auto.h"
#include "logs.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "settings.h"
#include "storage/localimageloader.h"
#include "ui/chat/attach/attach_prepare.h"

#include <algorithm>
#include <fstream>
#include <functional>

namespace LinkedAccounts {
namespace {

using json = nlohmann::json;

struct LinkRecord {
	uint64 owner = 0;
	uint64 source = 0;
	PeerId sourcePeer;
	PeerId fakePeer;
	bool user = false;
	QString title;
};

struct ActiveLink : public base::has_weak_ptr {
	ActiveLink(
		LinkRecord record,
		not_null<Main::Session*> owner,
		not_null<Main::Session*> source,
		not_null<History*> fakeHistory,
		not_null<PeerData*> sourcePeer)
	: record(std::move(record))
	, owner(owner)
	, source(source)
	, ownerSession(base::make_weak(owner.get()))
	, sourceSession(base::make_weak(source.get()))
	, fakeHistory(fakeHistory)
	, sourcePeer(sourcePeer) {
	}

	LinkRecord record;
	not_null<Main::Session*> owner;
	not_null<Main::Session*> source;
	base::weak_ptr<Main::Session> ownerSession;
	base::weak_ptr<Main::Session> sourceSession;
	not_null<History*> fakeHistory;
	not_null<PeerData*> sourcePeer;
	MsgId nextFakeId = MsgId(1);
	bool backfilling = false;
	std::vector<FullMsgId> pending;
	std::map<FullMsgId, FullMsgId> mirrored;
	std::map<PeerId, PeerId> senders;
	rpl::lifetime lifetime;
};

std::vector<LinkRecord> _records;
std::vector<std::unique_ptr<ActiveLink>> _active;
rpl::lifetime _domainLifetime;
rpl::lifetime _sessionsLifetime;
uint64 _nextFakeBare = 0x0000FF0000000001ULL;
uint64 _nextSenderBare = 0x0000FF0200000001ULL;
constexpr auto kBackfillPages = 5;
constexpr auto kBackfillLimit = 100;

[[nodiscard]] QString LinksPath() {
	return cWorkingDir() + u"tdata/ayu_linked_accounts.json"_q;
}

[[nodiscard]] QString LinkedTitle(not_null<PeerData*> peer) {
	return u"[%1] %2"_q.arg(
		tr::ayu_LinkedLabel(tr::now),
		peer->name());
}

[[nodiscard]] Main::Session *FindSession(uint64 uniqueId) {
	for (const auto &[index, account] : Core::App().domain().accounts()) {
		if (account->sessionExists()
			&& account->session().uniqueId() == uniqueId) {
			return &account->session();
		}
	}
	return nullptr;
}

[[nodiscard]] bool IsSyntheticPeer(PeerId id) {
	return (id.value & PeerId::kChatTypeMask) >= 0x0000FF0000000000ULL;
}

[[nodiscard]] bool FakePeerUsed(PeerId id) {
	return std::any_of(_records.begin(), _records.end(), [&](
			const LinkRecord &record) {
		return record.fakePeer == id;
	});
}

[[nodiscard]] PeerId NextFakePeer(bool user) {
	for (;;) {
		const auto bare = _nextFakeBare;
		_nextFakeBare += 2;
		if (_nextFakeBare >= (BareId(1) << 48)) {
			_nextFakeBare = 0x0000FF0000000001ULL;
		}
		const auto result = user
			? PeerId(UserId(bare))
			: PeerId(ChatId(bare));
		if (!FakePeerUsed(result)) {
			return result;
		}
	}
}

[[nodiscard]] PeerId NextFakeSender() {
	const auto bare = _nextSenderBare;
	_nextSenderBare += 2;
	return PeerId(UserId(bare));
}

void Load() {
	std::ifstream file(LinksPath().toStdString());
	if (!file.good()) {
		return;
	}
	try {
		auto root = json();
		file >> root;
		_records.clear();
		if (root.contains("links") && root["links"].is_array()) {
			for (const auto &value : root["links"]) {
				LinkRecord record;
				record.owner = value.value("owner", 0ULL);
				record.source = value.value("source", 0ULL);
				record.sourcePeer = PeerId(PeerIdHelper{
					value.value("sourcePeer", 0ULL)
				});
				record.fakePeer = PeerId(PeerIdHelper{
					value.value("fakePeer", 0ULL)
				});
				record.user = value.value("user", false);
				record.title = QString::fromStdString(
					value.value("title", std::string()));
				if (record.owner
					&& record.source
					&& record.sourcePeer
					&& record.fakePeer) {
					_records.push_back(std::move(record));
				}
			}
		}
	} catch (...) {
		LOG(("LinkedAccounts: failed to read links file."));
	}
}

void Save() {
	auto links = json::array();
	for (const auto &record : _records) {
		links.push_back(json{
			{ "owner", record.owner },
			{ "source", record.source },
			{ "sourcePeer", record.sourcePeer.value },
			{ "fakePeer", record.fakePeer.value },
			{ "user", record.user },
			{ "title", record.title.toStdString() },
		});
	}
	auto root = json{
		{ "version", 1 },
		{ "links", std::move(links) },
	};
	std::ofstream file(LinksPath().toStdString());
	file << root.dump(4);
}

void EnableGhostMode(not_null<Main::Session*> session) {
	auto &ghost = AyuSettings::ghost(session);
	if (!ghost.sendReadMessagesLocked()) {
		ghost.setSendReadMessages(false);
	}
	if (!ghost.sendReadStoriesLocked()) {
		ghost.setSendReadStories(false);
	}
	if (!ghost.sendOnlinePacketsLocked()) {
		ghost.setSendOnlinePackets(false);
	}
	if (!ghost.sendUploadProgressLocked()) {
		ghost.setSendUploadProgress(false);
	}
	if (!ghost.sendOfflinePacketAfterOnlineLocked()) {
		ghost.setSendOfflinePacketAfterOnline(true);
	}
}

[[nodiscard]] not_null<PeerData*> EnsureFakePeer(
		not_null<Main::Session*> owner,
		const LinkRecord &record) {
	const auto &title = record.title;
	if (record.user) {
		const auto user = owner->data().user(peerToUser(record.fakePeer));
		user->setName(title, QString(), QString(), QString());
		user->setPhoto(MTP_userProfilePhotoEmpty());
		user->setNoForwardsFlags(true, true);
		user->setLoadedStatus(PeerData::LoadedStatus::Normal);
		return not_null<PeerData*>(user.get());
	}
	const auto chat = owner->data().chat(peerToChat(record.fakePeer));
	chat->setName(title);
	chat->setPhoto(MTP_chatPhotoEmpty());
	chat->setVersion(1);
	chat->setFlags(chat->flags() | ChatDataFlag::NoForwards);
	chat->setLoadedStatus(PeerData::LoadedStatus::Normal);
	return not_null<PeerData*>(chat.get());
}

void RenameFake(ActiveLink *state) {
	const auto title = LinkedTitle(state->sourcePeer);
	if (state->record.title == title) {
		return;
	}
	state->record.title = title;
	if (const auto user = state->fakeHistory->peer->asUser()) {
		user->setName(title, QString(), QString(), QString());
	} else if (const auto chat = state->fakeHistory->peer->asChat()) {
		chat->setName(title);
	}
	state->owner->data().refreshChatListEntry(state->fakeHistory);
}

[[nodiscard]] PeerId FakeSender(
		ActiveLink *state,
		not_null<PeerData*> from) {
	if (const auto i = state->senders.find(from->id)
		; i != state->senders.end()) {
		return i->second;
	}
	const auto id = NextFakeSender();
	const auto user = state->owner->data().user(peerToUser(id));
	user->setName(from->name(), QString(), QString(), QString());
	user->setPhoto(MTP_userProfilePhotoEmpty());
	user->setLoadedStatus(PeerData::LoadedStatus::Normal);
	state->senders.emplace(from->id, id);
	return id;
}

void MirrorItem(
		ActiveLink *state,
		not_null<HistoryItem*> item,
		bool backfill = false) {
	if (!item->isRegular()) {
		return;
	}
	if (!backfill && state->backfilling) {
		state->pending.push_back(item->fullId());
		return;
	}
	if (state->mirrored.contains(item->fullId())) {
		return;
	}

	const auto fromPeer = item->from();
	const auto from = item->out()
		? state->owner->user()->id
		: fromPeer
		? FakeSender(state, fromPeer)
		: state->fakeHistory->peer->id;
	const auto id = state->nextFakeId++;
	const auto media = item->media();
	if (!backfill
		&& media
		&& !media->webpage()
		&& (media->photo() || media->document())) {
		auto fields = HistoryItemCommonFields();
		fields.id = state->owner->data().nextLocalMessageId();
		fields.flags = MessageFlag::HasFromId
			| (item->out() ? MessageFlag::Outgoing : MessageFlag())
			| MessageFlag::ClientSideUnread
			| MessageFlag::BeingSent;
		fields.from = from;
		fields.date = item->date();
		fields.ignoreForwardFrom = true;
		const auto fake = state->fakeHistory->addNewLocalMessage(
			std::move(fields),
			item);
		fake->setRealId(id);
		state->mirrored.emplace(item->fullId(), fake->fullId());
		state->owner->data().sendHistoryChangeNotifications();
		return;
	}

	auto text = item->originalText();
	if (media && !media->webpage()) {
		if (text.text.isEmpty()) {
			text.text = u"[Media]"_q;
			text.entities.clear();
		} else {
			text.text += u"\n[Media]"_q;
		}
	}
	if (text.text.isEmpty()) {
		return;
	}
	const auto flags = MTPDmessage::Flag::f_from_id
		| MTPDmessage::Flag::f_entities
		| (item->out() ? MTPDmessage::Flag::f_out : MTPDmessage::Flag());
	const auto message = MTP_message(
		MTP_flags(flags),
		MTP_int(int(id.bare)),
		peerToMTP(from),
		MTPint(), // from_boosts_applied
		MTPstring(), // from_rank
		peerToMTP(state->fakeHistory->peer->id),
		MTPPeer(), // saved_peer_id
		MTPMessageFwdHeader(),
		MTPlong(), // via_bot_id
		MTPlong(), // via_business_bot_id
		MTPPeer(), // guestchat_via_from
		MTPMessageReplyHeader(),
		MTP_int(item->date()),
		MTP_string(text.text),
		MTPMessageMedia(),
		MTPReplyMarkup(),
		Api::EntitiesToMTP(state->owner.get(), text.entities),
		MTPint(), // views
		MTPint(), // forwards
		MTPMessageReplies(),
		MTPint(), // edit_date
		MTPstring(), // post_author
		MTPlong(), // grouped_id
		MTPMessageReactions(),
		MTPVector<MTPRestrictionReason>(),
		MTPint(), // ttl_period
		MTPint(), // quick_reply_shortcut_id
		MTPlong(), // effect
		MTPFactCheck(),
		MTPint(), // report_delivery_until_date
		MTPlong(), // paid_message_stars
		MTPSuggestedPost(),
		MTPint(), // schedule_repeat_period
		MTPstring(), // summary_from_language
		MTPRichMessage());

	const auto fake = state->fakeHistory->addNewMessage(
		id,
		message,
		backfill
			? MessageFlags()
			: MessageFlags(MessageFlag::ClientSideUnread),
		backfill ? NewMessageType::Last : NewMessageType::Unread);
	state->mirrored.emplace(item->fullId(), fake->fullId());
	state->owner->data().sendHistoryChangeNotifications();
}

void MirrorEdit(ActiveLink *state, not_null<HistoryItem*> item) {
	const auto i = state->mirrored.find(item->fullId());
	if (i == state->mirrored.end()) {
		return;
	}
	if (const auto fake = state->owner->data().message(i->second)) {
		fake->setText(item->originalText());
		state->owner->data().refreshChatListEntry(state->fakeHistory);
	}
}

void MirrorDestroy(ActiveLink *state, not_null<HistoryItem*> item) {
	const auto i = state->mirrored.find(item->fullId());
	if (i == state->mirrored.end()) {
		return;
	}
	if (const auto fake = state->owner->data().message(i->second)) {
		fake->destroy();
	}
	state->mirrored.erase(i);
	state->owner->data().refreshChatListEntry(state->fakeHistory);
}

void StartMirroring(ActiveLink *state) {
	state->source->data().newItemAdded(
	) | rpl::filter([=](not_null<HistoryItem*> item) {
		return item->history()->peer.get() == state->sourcePeer.get();
	}) | rpl::on_next([=](not_null<HistoryItem*> item) {
		MirrorItem(state, item);
	}, state->lifetime);

	state->source->data().itemIdChanged(
	) | rpl::filter([=](Data::Session::IdChange change) {
		return change.newId.peer == state->sourcePeer->id;
	}) | rpl::on_next([=](Data::Session::IdChange change) {
		const auto old = FullMsgId(change.newId.peer, change.oldId);
		if (const auto i = state->mirrored.find(old)
			; i != state->mirrored.end()) {
			const auto fake = i->second;
			state->mirrored.erase(i);
			state->mirrored.emplace(change.newId, fake);
		} else if (const auto item = state->source->data().message(
				change.newId)) {
			MirrorItem(state, item);
		}
	}, state->lifetime);

	state->source->changes().realtimeMessageUpdates(
		Data::MessageUpdate::Flag::Edited
	) | rpl::filter([=](Data::MessageUpdate update) {
		return update.item->history()->peer.get() == state->sourcePeer.get();
	}) | rpl::on_next([=](Data::MessageUpdate update) {
		MirrorEdit(state, update.item);
	}, state->lifetime);

	state->source->changes().realtimeMessageUpdates(
		Data::MessageUpdate::Flag::Destroyed
	) | rpl::filter([=](Data::MessageUpdate update) {
		return update.item->history()->peer.get() == state->sourcePeer.get();
	}) | rpl::on_next([=](Data::MessageUpdate update) {
		MirrorDestroy(state, update.item);
	}, state->lifetime);

	state->source->changes().realtimeNameUpdates(
		state->sourcePeer
	) | rpl::on_next([=](Data::NameUpdate) {
		RenameFake(state);
	}, state->lifetime);
}

void ClearFakeHistory(not_null<Main::Session*> owner, PeerId fakePeer);

struct BackfillData {
	base::weak_ptr<ActiveLink> link;
	std::vector<FullMsgId> collected;
	int pages = 0;
	bool finished = false;
	std::function<void(MsgId)> next;
	std::function<void()> finish;
};

void Backfill(ActiveLink *state) {
	if (state->backfilling) {
		return;
	}
	state->backfilling = true;
	const auto data = std::make_shared<BackfillData>();
	data->link = base::make_weak(state);
	data->finish = [data] {
		if (data->finished) {
			return;
		}
		data->finished = true;
		if (const auto state = data->link.get()) {
			state->backfilling = false;
			auto ids = std::move(data->collected);
			std::sort(ids.begin(), ids.end(), [](const FullMsgId &a, const FullMsgId &b) {
				return a.msg < b.msg;
			});
			ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
			for (const auto &id : ids) {
				if (const auto item = state->source->data().message(id)) {
					MirrorItem(state, item, true);
				}
			}
			auto pending = std::move(state->pending);
			state->pending.clear();
			std::sort(pending.begin(), pending.end(), [](const FullMsgId &a, const FullMsgId &b) {
				return a.msg < b.msg;
			});
			for (const auto &id : pending) {
				if (const auto item = state->source->data().message(id)) {
					MirrorItem(state, item);
				}
			}
			state->fakeHistory->setUnreadCount(0);
			state->owner->data().sendHistoryChangeNotifications();
		}
		data->next = nullptr;
	};
	data->next = [data](MsgId offset) {
		const auto state = data->link.get();
		if (!state || data->finished) {
			return;
		} else if (data->pages >= kBackfillPages) {
			data->finish();
			return;
		}
		state->source->api().request(MTPmessages_GetHistory(
			state->sourcePeer->input(),
			MTP_int(int(offset.bare)),
			MTP_int(0), // offset_date
			MTP_int(0), // add_offset
			MTP_int(kBackfillLimit),
			MTP_int(0), // max_id
			MTP_int(0), // min_id
			MTP_long(0) // hash
		)).done([data, offset](const MTPmessages_Messages &result) {
			const auto state = data->link.get();
			if (!state || data->finished) {
				return;
			}
			const auto handle = [&](auto &messages) {
				state->source->data().processUsers(messages.vusers());
				state->source->data().processChats(messages.vchats());
				return &messages.vmessages().v;
			};
			const auto list = result.match([&](
					const MTPDmessages_messages &data) {
				return handle(data);
			}, [&](const MTPDmessages_messagesSlice &data) {
				return handle(data);
			}, [&](const MTPDmessages_channelMessages &data) {
				return handle(data);
			}, [&](const MTPDmessages_messagesNotModified &) {
				return (const QVector<MTPMessage>*)nullptr;
			});
			if (!list || list->isEmpty()) {
				data->finish();
				return;
			}
			state->source->data().processMessages(
				*list,
				NewMessageType::Existing);
			for (const auto &message : *list) {
				const auto id = IdFromMessage(message);
				if (const auto item = state->source->data().message(
						state->sourcePeer,
						id)) {
					data->collected.push_back(item->fullId());
				}
			}
			++data->pages;
			const auto oldest = IdFromMessage(list->back());
			if (list->size() == kBackfillLimit
				&& oldest.bare > 1
				&& oldest != offset) {
				data->next(oldest);
			} else {
				data->finish();
			}
		}).fail([data] {
			data->finish();
		}).send();
	};
	data->next(MsgId(0));
}

void Rebuild() {
	for (const auto &state : _active) {
		const auto owner = FindSession(state->record.owner);
		const auto source = FindSession(state->record.source);
		if (!owner || !source) {
			if (const auto aliveOwner = state->ownerSession.get()) {
				ClearFakeHistory(not_null<Main::Session*>(aliveOwner), state->record.fakePeer);
			}
		}
	}
	_active.clear();
	for (const auto &record : _records) {
		const auto owner = FindSession(record.owner);
		const auto source = FindSession(record.source);
		if (!owner || !source) {
			continue;
		}
		const auto ownerStrong = not_null(owner);
		const auto sourceStrong = not_null(source);
		const auto sourcePeer = sourceStrong->data().peer(record.sourcePeer);
		auto updated = record;
		if (sourcePeer->isLoaded()) {
			updated.title = LinkedTitle(sourcePeer);
		}
		EnsureFakePeer(ownerStrong, updated);

		const auto fakeHistory = ownerStrong->data().history(updated.fakePeer);
		if (!fakeHistory->folderKnown()) {
			fakeHistory->clearFolder();
		}
		ownerStrong->data().refreshChatListEntry(fakeHistory);

		auto state = std::make_unique<ActiveLink>(
			updated,
			ownerStrong,
			sourceStrong,
			fakeHistory,
			sourcePeer);
		state->nextFakeId = MsgId(fakeHistory->maxMsgId().bare + 1);
		StartMirroring(state.get());

		const auto sourceHistory = sourceStrong->data().history(sourcePeer);
		if (!fakeHistory->lastMessage()) {
			Backfill(state.get());
		} else if (const auto last = sourceHistory->lastMessage()) {
			const auto fakeLast = fakeHistory->lastMessage();
			if (last->isRegular()
				&& (!fakeLast || last->date() > fakeLast->date())) {
				MirrorItem(state.get(), last);
			}
		}
		_active.push_back(std::move(state));
	}
}

void ClearFakeHistory(not_null<Main::Session*> owner, PeerId fakePeer) {
	if (const auto history = owner->data().historyLoaded(fakePeer)) {
		history->clear(History::ClearType::DeleteChat);
		owner->data().removeChatListEntry(history);
	}
}

void WatchSessions() {
	_sessionsLifetime.destroy();
	for (const auto &[index, account] : Core::App().domain().accounts()) {
		account->sessionChanges(
		) | rpl::on_next([](Main::Session *) {
			Rebuild();
		}, _sessionsLifetime);
	}
}

} // namespace

void Initialize() {
	Load();
	Core::App().domain().accountsChanges(
	) | rpl::on_next([] {
		WatchSessions();
		Rebuild();
	}, _domainLifetime);
	WatchSessions();
	Rebuild();
}

bool IsLinkedPeer(not_null<PeerData*> peer) {
	if (IsSyntheticPeer(peer->id)) {
		return true;
	}
	for (const auto &state : _active) {
		if (state->fakeHistory->peer.get() == peer.get()) {
			return true;
		}
	}
	const auto sessionId = peer->session().uniqueId();
	for (const auto &record : _records) {
		if (record.owner == sessionId && record.fakePeer == peer->id) {
			return true;
		}
	}
	return false;
}

bool IsLinkedHistory(not_null<History*> history) {
	if (IsSyntheticPeer(history->peer->id)) {
		return true;
	}
	for (const auto &state : _active) {
		if (state->fakeHistory.get() == history.get()) {
			return true;
		}
	}
	const auto sessionId = history->session().uniqueId();
	for (const auto &record : _records) {
		if (record.owner == sessionId
			&& record.fakePeer == history->peer->id) {
			return true;
		}
	}
	return false;
}

bool LinkTo(
		not_null<Main::Session*> owner,
		not_null<Main::Session*> source,
		not_null<PeerData*> peer) {
	if (owner.get() == source.get()) {
		return false;
	}
	for (const auto &record : _records) {
		if (record.owner == owner->uniqueId()
			&& record.source == source->uniqueId()
			&& record.sourcePeer == peer->id) {
			return false;
		}
	}
	LinkRecord record;
	record.owner = owner->uniqueId();
	record.source = source->uniqueId();
	record.sourcePeer = peer->id;
	record.user = peer->isUser();
	record.fakePeer = NextFakePeer(record.user);
	record.title = LinkedTitle(peer);
	_records.push_back(record);
	Save();
	EnableGhostMode(source);
	Rebuild();
	return true;
}

bool UnlinkFrom(
		not_null<Main::Session*> owner,
		not_null<Main::Session*> source,
		not_null<PeerData*> peer) {
	const auto i = std::find_if(_records.begin(), _records.end(), [&](
			const LinkRecord &record) {
		return record.owner == owner->uniqueId()
			&& record.source == source->uniqueId()
			&& record.sourcePeer == peer->id;
	});
	if (i == _records.end()) {
		return false;
	}
	const auto record = *i;
	_records.erase(i);
	Save();
	if (const auto ownerSession = FindSession(record.owner)) {
		ClearFakeHistory(ownerSession, record.fakePeer);
	}
	Rebuild();
	return true;
}

bool IsLinkedTo(
		not_null<Main::Session*> owner,
		not_null<Main::Session*> source,
		not_null<PeerData*> peer) {
	for (const auto &record : _records) {
		if (record.owner == owner->uniqueId()
			&& record.source == source->uniqueId()
			&& record.sourcePeer == peer->id) {
			return true;
		}
	}
	return false;
}

void UnlinkFake(not_null<PeerData*> fakePeer) {
	const auto i = std::find_if(_records.begin(), _records.end(), [&](
			const LinkRecord &record) {
		return record.fakePeer == fakePeer->id;
	});
	if (i == _records.end()) {
		return;
	}
	const auto record = *i;
	_records.erase(i);
	Save();
	if (const auto owner = FindSession(record.owner)) {
		ClearFakeHistory(owner, record.fakePeer);
	}
	Rebuild();
}

void RemapReply(ActiveLink *state, FullReplyTo &replyTo) {
	if (!replyTo.messageId) {
		return;
	}
	const auto fakeId = replyTo.messageId;
	if (fakeId.peer != state->fakeHistory->peer->id) {
		replyTo = FullReplyTo();
		return;
	}
	for (const auto &[sourceId, mirroredId] : state->mirrored) {
		if (mirroredId == fakeId) {
			if (sourceId.msg.bare < 0) {
				break;
			}
			replyTo.messageId = sourceId;
			replyTo.topicRootId = MsgId();
			replyTo.monoforumPeerId = PeerId();
			return;
		}
	}
	replyTo = FullReplyTo();
}

void ForwardFiles(
		Ui::PreparedList &&list,
		SendMediaType type,
		std::shared_ptr<SendingAlbum> album,
		const Api::SendAction &action) {
	for (const auto &state : _active) {
		if (state->fakeHistory.get() != action.history.get()) {
			continue;
		}
		auto options = action.options;
		options.sendAs = nullptr;
		auto sourceHistory = state->source->data().history(
			state->record.sourcePeer);
		auto sourceAction = Api::SendAction(
			not_null<Data::Thread*>(sourceHistory.get()),
			options);
		sourceAction.replyTo = action.replyTo;
		RemapReply(state.get(), sourceAction.replyTo);
		sourceAction.clearDraft = false;
		sourceAction.generateLocal = true;
		state->source->api().sendFiles(
			std::move(list),
			type,
			std::move(album),
			std::move(sourceAction));
		return;
	}
}

bool TrySend(Api::MessageToSend &message) {
	const auto history = message.action.history;
	for (const auto &state : _active) {
		if (state->fakeHistory.get() != history.get()) {
			continue;
		}
		auto options = message.action.options;
		options.sendAs = nullptr;
		auto sourceHistory = state->source->data().history(
			state->record.sourcePeer);
		auto action = Api::SendAction(
			not_null<Data::Thread*>(sourceHistory.get()),
			options);
		action.replyTo = message.action.replyTo;
		RemapReply(state.get(), action.replyTo);
		action.clearDraft = false;
		action.generateLocal = true;
		auto forward = Api::MessageToSend(std::move(action));
		forward.textWithTags = message.textWithTags;
		forward.webPage = message.webPage;
		state->source->api().sendMessage(std::move(forward));
		return true;
	}
	if (IsSyntheticPeer(history->peer->id)) {
		return true;
	}
	const auto sessionId = history->session().uniqueId();
	const auto fakePeer = history->peer->id;
	const auto inactive = std::any_of(
		_records.begin(),
		_records.end(),
		[&](const LinkRecord &record) {
			return record.owner == sessionId
				&& record.fakePeer == fakePeer;
		});
	return inactive;
}

QColor RowTint(bool active, bool selected) {
	auto result = QColor(128, 82, 255);
	result.setAlpha(active ? 44 : selected ? 34 : 20);
	return result;
}

} // namespace LinkedAccounts
