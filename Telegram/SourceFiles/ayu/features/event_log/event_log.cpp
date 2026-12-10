// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/features/event_log/event_log.h"

#include "ayu/features/linked_accounts/linked_accounts.h"
#include "ayu/libs/json.hpp"
#include "ayu/libs/json_ext.hpp"
#include "base/unixtime.h"
#include "core/application.h"
#include "data/data_changes.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_folder.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "history/history.h"
#include "history/history_item.h"
#include "lang_auto.h"
#include "logs.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "settings.h"

#include <algorithm>
#include <fstream>

namespace EventLog {
namespace {

using json = nlohmann::json;

constexpr auto kLogChatBare = 0x0000FF0300000001ULL;
constexpr auto kLogSenderBare = 0x0000FF0300000003ULL;
constexpr auto kMaxEvents = 300;
constexpr auto kMaxBioLength = 160;
constexpr auto kBlockedRepeatSeconds = TimeId(24 * 60 * 60);

struct StoredEvent {
	TimeId date = 0;
	QString text;
};

struct ProfileSnapshot {
	QString name;
	QString username;
	QString about;
	uint64 photoId = 0;
	bool nameKnown = false;
	bool usernameKnown = false;
	bool aboutKnown = false;
	bool photoKnown = false;
};

struct AccountData {
	std::map<PeerId, ProfileSnapshot> profiles;
	std::map<PeerId, bool> membership;
	std::map<PeerId, TimeId> blocked;
	std::vector<StoredEvent> events;
};

struct AccountState {
	AccountState(
		not_null<Main::Session*> session,
		not_null<History*> history,
		not_null<PeerData*> sender)
	: session(session)
	, history(history)
	, sender(sender) {
	}

	not_null<Main::Session*> session;
	not_null<History*> history;
	not_null<PeerData*> sender;
	MsgId nextId = MsgId(1);
	AccountData data;
	rpl::lifetime lifetime;
};

std::map<uint64, AccountData> _stored;
std::map<uint64, std::unique_ptr<AccountState>> _accounts;
rpl::lifetime _domainLifetime;
rpl::lifetime _sessionsLifetime;

[[nodiscard]] QString LogPath() {
	return cWorkingDir() + u"tdata/ayu_event_log.json"_q;
}

[[nodiscard]] PeerId LogPeerId() {
	return PeerId(ChatId(kLogChatBare));
}

[[nodiscard]] PeerId LogSenderId() {
	return PeerId(UserId(kLogSenderBare));
}

[[nodiscard]] QString TextOrDash(const QString &value) {
	return value.isEmpty() ? u"—"_q : value;
}

[[nodiscard]] QString UsernameOrDash(const QString &value) {
	return value.isEmpty() ? u"—"_q : (u"@"_q + value);
}

[[nodiscard]] QString Truncate(QString value) {
	value = value.simplified();
	if (value.size() <= kMaxBioLength) {
		return value;
	}
	return value.left(kMaxBioLength - 1) + QChar(0x2026);
}

[[nodiscard]] bool IsLogPeerId(PeerId id) {
	return id == LogPeerId();
}

[[nodiscard]] bool IsEligibleUser(not_null<PeerData*> peer) {
	const auto user = peer->asUser();
	if (!user
		|| !user->isLoaded()
		|| user->isSelf()
		|| user->isBot()
		|| user->isServiceUser()) {
		return false;
	} else if (IsLogPeerId(peer->id)
		|| LinkedAccounts::IsLinkedPeer(peer)) {
		return false;
	}
	const auto history = user->owner().historyLoaded(user);
	return history && history->inChatList();
}

[[nodiscard]] bool IsEligibleMembership(not_null<PeerData*> peer) {
	if (!peer->isLoaded()
		|| IsLogPeerId(peer->id)
		|| LinkedAccounts::IsLinkedPeer(peer)) {
		return false;
	} else if (const auto channel = peer->asChannel()) {
		return !channel->isCommunity();
	}
	return peer->isChat();
}

[[nodiscard]] bool IsIn(not_null<PeerData*> peer) {
	if (const auto channel = peer->asChannel()) {
		return channel->amIn();
	} else if (const auto chat = peer->asChat()) {
		return chat->amIn();
	}
	return false;
}

[[nodiscard]] bool HaveLeft(not_null<PeerData*> peer) {
	if (const auto channel = peer->asChannel()) {
		return channel->haveLeft();
	} else if (const auto chat = peer->asChat()) {
		return chat->haveLeft();
	}
	return false;
}

[[nodiscard]] AccountState *FindState(Main::Session *session) {
	if (!session) {
		return nullptr;
	}
	const auto i = _accounts.find(session->uniqueId());
	return (i == _accounts.end()) ? nullptr : i->second.get();
}

[[nodiscard]] MTP_message MakeLogMessage(
		AccountState &state,
		MsgId id,
		TimeId date,
		const QString &text) {
	const auto flags = MTPDmessage::Flag::f_from_id;
	return MTP_message(
		MTP_flags(flags),
		MTP_int(int(id.bare)),
		peerToMTP(state.sender->id),
		MTPint(), // from_boosts_applied
		MTPstring(), // from_rank
		peerToMTP(state.history->peer->id),
		MTPPeer(), // saved_peer_id
		MTPMessageFwdHeader(),
		MTPlong(), // via_bot_id
		MTPlong(), // via_business_bot_id
		MTPPeer(), // guestchat_via_from
		MTPMessageReplyHeader(),
		MTP_int(date),
		MTP_string(text),
		MTPMessageMedia(),
		MTPReplyMarkup(),
		MTPVector<MTPMessageEntity>(),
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
}

void Save();

void AddEvent(AccountState &state, const QString &text, bool unread) {
	if (text.isEmpty()) {
		return;
	}
	const auto date = base::unixtime::now();
	const auto id = state.nextId++;
	state.history->addNewMessage(
		id,
		MakeLogMessage(state, id, date, text),
		unread
			? MessageFlags(MessageFlag::ClientSideUnread)
			: MessageFlags(),
		unread ? NewMessageType::Unread : NewMessageType::Last);
	if (!unread) {
		return;
	}
	state.data.events.push_back({ date, text });
	if (state.data.events.size() > kMaxEvents) {
		state.data.events.erase(
			state.data.events.begin(),
			state.data.events.begin()
				+ (state.data.events.size() - kMaxEvents));
	}
	state.session->data().sendHistoryChangeNotifications();
	Save();
}

void Replay(AccountState &state) {
	for (const auto &event : state.data.events) {
		const auto id = state.nextId++;
		state.history->addNewMessage(
			id,
			MakeLogMessage(state, id, event.date, event.text),
			MessageFlags(),
			NewMessageType::Last);
	}
	state.history->setUnreadCount(0);
	state.session->data().sendHistoryChangeNotifications();
}

void HandleProfile(
		AccountState &state,
		not_null<PeerData*> peer,
		Data::PeerUpdate::Flag flag) {
	if (!IsEligibleUser(peer)) {
		return;
	}
	const auto user = peer->asUser();
	auto &snapshot = state.data.profiles[user->id];
	if (flag == Data::PeerUpdate::Flag::Name) {
		const auto now = user->name();
		if (!snapshot.nameKnown) {
			snapshot.name = now;
			snapshot.nameKnown = true;
			return;
		} else if (snapshot.name == now) {
			return;
		}
		const auto old = snapshot.name;
		snapshot.name = now;
		AddEvent(state, tr::ayu_EventLogNameChanged(
			tr::now,
			lt_user,
			TextOrDash(now),
			lt_old,
			TextOrDash(old),
			lt_new,
			TextOrDash(now)), true);
	} else if (flag == Data::PeerUpdate::Flag::Username) {
		const auto now = user->username();
		if (!snapshot.usernameKnown) {
			snapshot.username = now;
			snapshot.usernameKnown = true;
			return;
		} else if (snapshot.username == now) {
			return;
		}
		const auto old = snapshot.username;
		snapshot.username = now;
		AddEvent(state, tr::ayu_EventLogUsernameChanged(
			tr::now,
			lt_user,
			TextOrDash(user->name()),
			lt_old,
			UsernameOrDash(old),
			lt_new,
			UsernameOrDash(now)), true);
	} else if (flag == Data::PeerUpdate::Flag::Photo) {
		if (user->userpicPhotoUnknown()) {
			return;
		}
		const auto now = uint64(user->userpicPhotoId());
		if (!snapshot.photoKnown) {
			snapshot.photoId = now;
			snapshot.photoKnown = true;
			return;
		} else if (snapshot.photoId == now) {
			return;
		}
		snapshot.photoId = now;
		AddEvent(state, tr::ayu_EventLogPhotoChanged(
			tr::now,
			lt_user,
			TextOrDash(user->name())), true);
	} else if (flag == Data::PeerUpdate::Flag::About) {
		const auto now = user->about();
		if (!snapshot.aboutKnown) {
			snapshot.about = now;
			snapshot.aboutKnown = !now.isEmpty();
			return;
		} else if (snapshot.about == now) {
			return;
		}
		const auto old = snapshot.about;
		snapshot.about = now;
		if (now.isEmpty()) {
			return;
		}
		AddEvent(state, tr::ayu_EventLogBioChanged(
			tr::now,
			lt_user,
			TextOrDash(user->name()),
			lt_old,
			Truncate(old),
			lt_new,
			Truncate(now)), true);
	}
}

void HandleMembership(AccountState &state, not_null<PeerData*> peer) {
	if (!IsEligibleMembership(peer)) {
		return;
	}
	const auto now = IsIn(peer);
	const auto i = state.data.membership.find(peer->id);
	if (i == state.data.membership.end()) {
		state.data.membership.emplace(peer->id, now);
		return;
	} else if (i->second == now) {
		return;
	}
	const auto was = i->second;
	i->second = now;
	if (!was || now) {
		return;
	}
	const auto left = HaveLeft(peer);
	AddEvent(state, left
		? tr::ayu_EventLogLeft(
			tr::now,
			lt_chat,
			TextOrDash(peer->name()))
		: tr::ayu_EventLogRemoved(
			tr::now,
			lt_chat,
			TextOrDash(peer->name())), true);
}

void Reconcile(AccountState &state) {
	auto &data = state.session->data();
	for (const auto &entry : state.data.profiles) {
		const auto peer = data.peerLoaded(entry.first);
		if (!peer || !IsEligibleUser(not_null(peer))) {
			continue;
		}
		const auto strong = not_null(peer);
		HandleProfile(state, strong, Data::PeerUpdate::Flag::Name);
		HandleProfile(state, strong, Data::PeerUpdate::Flag::Username);
		HandleProfile(state, strong, Data::PeerUpdate::Flag::Photo);
		if (!strong->asUser()->about().isEmpty()) {
			HandleProfile(state, strong, Data::PeerUpdate::Flag::About);
		}
	}
	for (const auto &entry : state.data.membership) {
		const auto peer = data.peerLoaded(entry.first);
		if (peer && IsEligibleMembership(not_null(peer))) {
			HandleMembership(state, not_null(peer));
		}
	}
}

void Baseline(AccountState &state) {
	auto &data = state.session->data();
	data.enumerateUsers([&](not_null<UserData*> user) {
		if (!IsEligibleUser(user)) {
			return;
		}
		auto &snapshot = state.data.profiles[user->id];
		if (!snapshot.nameKnown) {
			snapshot.name = user->name();
			snapshot.nameKnown = true;
		}
		if (!snapshot.usernameKnown) {
			snapshot.username = user->username();
			snapshot.usernameKnown = true;
		}
		if (!snapshot.aboutKnown && !user->about().isEmpty()) {
			snapshot.about = user->about();
			snapshot.aboutKnown = true;
		}
		if (!snapshot.photoKnown && !user->userpicPhotoUnknown()) {
			snapshot.photoId = uint64(user->userpicPhotoId());
			snapshot.photoKnown = true;
		}
	});
	data.enumerateGroups([&](not_null<PeerData*> peer) {
		if (!IsEligibleMembership(peer)) {
			return;
		}
		if (const auto history = data.historyLoaded(peer)
			; history && history->inChatList()) {
			state.data.membership.emplace(peer->id, IsIn(peer));
		}
	});
	data.enumerateBroadcasts([&](not_null<ChannelData*> channel) {
		if (!IsEligibleMembership(channel)) {
			return;
		}
		if (const auto history = data.historyLoaded(channel)
			; history && history->inChatList()) {
			state.data.membership.emplace(channel->id, IsIn(channel));
		}
	});
}

void Subscribe(AccountState *state) {
	auto &changes = state->session->changes();
	changes.peerUpdates(
		Data::PeerUpdate::Flags(Data::PeerUpdate::Flag::Name)
	) | rpl::on_next([=](Data::PeerUpdate update) {
		HandleProfile(*state, update.peer, Data::PeerUpdate::Flag::Name);
	}, state->lifetime);
	changes.peerUpdates(
		Data::PeerUpdate::Flags(Data::PeerUpdate::Flag::Username)
	) | rpl::on_next([=](Data::PeerUpdate update) {
		HandleProfile(*state, update.peer, Data::PeerUpdate::Flag::Username);
	}, state->lifetime);
	changes.peerUpdates(
		Data::PeerUpdate::Flags(Data::PeerUpdate::Flag::Photo)
	) | rpl::on_next([=](Data::PeerUpdate update) {
		HandleProfile(*state, update.peer, Data::PeerUpdate::Flag::Photo);
	}, state->lifetime);
	changes.peerUpdates(
		Data::PeerUpdate::Flags(Data::PeerUpdate::Flag::About)
	) | rpl::on_next([=](Data::PeerUpdate update) {
		HandleProfile(*state, update.peer, Data::PeerUpdate::Flag::About);
	}, state->lifetime);
	changes.peerUpdates(
		Data::PeerUpdate::Flags(Data::PeerUpdate::Flag::ChannelAmIn)
	) | rpl::on_next([=](Data::PeerUpdate update) {
		HandleMembership(*state, update.peer);
	}, state->lifetime);
	changes.peerUpdates(
		Data::PeerUpdate::Flags(Data::PeerUpdate::Flag::Members)
	) | rpl::on_next([=](Data::PeerUpdate update) {
		HandleMembership(*state, update.peer);
	}, state->lifetime);
	state->session->data().chatsListLoadedEvents(
	) | rpl::on_next([=](Data::Folder *) {
		Reconcile(*state);
		Baseline(*state);
		Save();
	}, state->lifetime);
}

[[nodiscard]] json SerializeAccount(const AccountData &data) {
	auto profiles = json::object();
	for (const auto &[peerId, snapshot] : data.profiles) {
		profiles[std::to_string(peerId.value)] = json{
			{ "name", snapshot.name.toStdString() },
			{ "username", snapshot.username.toStdString() },
			{ "about", snapshot.about.toStdString() },
			{ "photoId", snapshot.photoId },
			{ "nameKnown", snapshot.nameKnown },
			{ "usernameKnown", snapshot.usernameKnown },
			{ "aboutKnown", snapshot.aboutKnown },
			{ "photoKnown", snapshot.photoKnown },
		};
	}
	auto membership = json::object();
	for (const auto &[peerId, in] : data.membership) {
		membership[std::to_string(peerId.value)] = in;
	}
	auto blocked = json::object();
	for (const auto &[peerId, at] : data.blocked) {
		blocked[std::to_string(peerId.value)] = at;
	}
	auto events = json::array();
	for (const auto &event : data.events) {
		events.push_back(json{
			{ "date", event.date },
			{ "text", event.text.toStdString() },
		});
	}
	return json{
		{ "profiles", std::move(profiles) },
		{ "membership", std::move(membership) },
		{ "blocked", std::move(blocked) },
		{ "events", std::move(events) },
	};
}

void Save() {
	auto accounts = json::object();
	for (const auto &[id, data] : _stored) {
		accounts[std::to_string(id)] = SerializeAccount(data);
	}
	for (const auto &[id, state] : _accounts) {
		accounts[std::to_string(id)] = SerializeAccount(state->data);
	}
	auto root = json{
		{ "version", 1 },
		{ "accounts", std::move(accounts) },
	};
	std::ofstream file(LogPath().toStdString());
	file << root.dump(4);
}

void Load() {
	std::ifstream file(LogPath().toStdString());
	if (!file.good()) {
		return;
	}
	try {
		auto root = json();
		file >> root;
		if (!root.contains("accounts") || !root["accounts"].is_object()) {
			return;
		}
		_stored.clear();
		for (const auto &[idText, account] : root["accounts"].items()) {
			const auto id = std::stoull(idText);
			AccountData data;
			if (account.contains("profiles") && account["profiles"].is_object()) {
				for (const auto &[peerText, value] : account["profiles"].items()) {
					ProfileSnapshot snapshot;
					snapshot.name = QString::fromStdString(
						value.value("name", std::string()));
					snapshot.username = QString::fromStdString(
						value.value("username", std::string()));
					snapshot.about = QString::fromStdString(
						value.value("about", std::string()));
					snapshot.photoId = value.value("photoId", 0ULL);
					snapshot.nameKnown = value.value("nameKnown", false);
					snapshot.usernameKnown = value.value("usernameKnown", false);
					snapshot.aboutKnown = value.value("aboutKnown", false);
					snapshot.photoKnown = value.value("photoKnown", false);
					data.profiles.emplace(
						PeerId(PeerIdHelper{ std::stoull(peerText) }),
						std::move(snapshot));
				}
			}
			if (account.contains("membership") && account["membership"].is_object()) {
				for (const auto &[peerText, value] : account["membership"].items()) {
					data.membership.emplace(
						PeerId(PeerIdHelper{ std::stoull(peerText) }),
						value.get<bool>());
				}
			}
			if (account.contains("blocked") && account["blocked"].is_object()) {
				for (const auto &[peerText, value] : account["blocked"].items()) {
					data.blocked.emplace(
						PeerId(PeerIdHelper{ std::stoull(peerText) }),
						TimeId(value.get<int>()));
				}
			}
			if (account.contains("events") && account["events"].is_array()) {
				for (const auto &value : account["events"]) {
					data.events.push_back({
						TimeId(value.value("date", 0)),
						QString::fromStdString(
							value.value("text", std::string())),
					});
				}
			}
			_stored.emplace(id, std::move(data));
		}
	} catch (...) {
		LOG(("EventLog: failed to read the log file."));
	}
}

void Attach(Main::Session *session) {
	if (!session) {
		return;
	}
	const auto id = session->uniqueId();
	if (_accounts.contains(id)) {
		return;
	}
	auto &data = session->data();
	const auto chat = data.chat(ChatId(kLogChatBare));
	chat->setName(tr::ayu_EventLogTitle(tr::now));
	chat->setPhoto(MTP_chatPhotoEmpty());
	chat->setVersion(1);
	chat->setLoadedStatus(PeerData::LoadedStatus::Normal);

	const auto history = data.history(chat);
	if (!history->folderKnown()) {
		history->clearFolder();
	}
	data.refreshChatListEntry(history);

	const auto sender = data.user(peerToUser(LogSenderId()));
	sender->setName(
		tr::ayu_EventLogSender(tr::now),
		QString(),
		QString(),
		QString());
	sender->setPhoto(MTP_userProfilePhotoEmpty());
	sender->setLoadedStatus(PeerData::LoadedStatus::Normal);

	auto state = std::make_unique<AccountState>(session, history, sender);
	if (const auto i = _stored.find(id); i != _stored.end()) {
		state->data = std::move(i->second);
		_stored.erase(i);
	}
	const auto raw = state.get();
	_accounts.emplace(id, std::move(state));
	Replay(*raw);
	Reconcile(*raw);
	Baseline(*raw);
	Subscribe(raw);
	Save();
}

void Refresh() {
	for (auto i = _accounts.begin(); i != _accounts.end();) {
		const auto account = &i->second->session->account();
		auto alive = false;
		for (const auto &[index, candidate] : Core::App().domain().accounts()) {
			if (candidate.get() == account && candidate->sessionExists()) {
				alive = true;
				break;
			}
		}
		if (alive) {
			++i;
		} else {
			_stored[i->first] = std::move(i->second->data);
			i = _accounts.erase(i);
		}
	}
	for (const auto &[index, account] : Core::App().domain().accounts()) {
		if (account->sessionExists()) {
			Attach(&account->session());
		}
	}
	Save();
}

void WatchSessions() {
	_sessionsLifetime.destroy();
	for (const auto &[index, account] : Core::App().domain().accounts()) {
		account->sessionChanges(
		) | rpl::on_next([](Main::Session *) {
			Refresh();
		}, _sessionsLifetime);
	}
}

} // namespace

void Initialize() {
	Load();
	Core::App().domain().accountsChanges(
	) | rpl::on_next([] {
		WatchSessions();
		Refresh();
	}, _domainLifetime);
	WatchSessions();
	Refresh();
}

void ObserveSendFailure(
		not_null<PeerData*> peer,
		const QString &errorType) {
	if (errorType != u"USER_IS_BLOCKED"_q || !peer->isUser()) {
		return;
	}
	const auto state = FindState(&peer->session());
	if (!state) {
		return;
	}
	const auto now = base::unixtime::now();
	const auto i = state->data.blocked.find(peer->id);
	if (i != state->data.blocked.end()
		&& now >= i->second
		&& (now - i->second) < kBlockedRepeatSeconds) {
		return;
	}
	state->data.blocked[peer->id] = now;
	AddEvent(*state, tr::ayu_EventLogBlocked(
		tr::now,
		lt_user,
		TextOrDash(peer->name())), true);
}

bool IsLogPeer(not_null<PeerData*> peer) {
	return IsLogPeerId(peer->id)
		&& _accounts.contains(peer->session().uniqueId());
}

bool IsLogHistory(not_null<History*> history) {
	return IsLogPeer(history->peer);
}

} // namespace EventLog
