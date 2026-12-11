// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/features/user_lookup/user_lookup.h"

#include "apiwrap.h"
#include "base/weak_ptr.h"
#include "boxes/abstract_box.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_peer_id.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "lang_auto.h"
#include "main/main_session.h"
#include "ui/layers/generic_box.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/labels.h"
#include "styles/style_layers.h"
#include "styles/style_widgets.h"
#include "window/window_session_controller.h"

#include <QRegularExpression>
#include <QStringList>

#include <memory>

namespace UserLookup {
namespace {

[[nodiscard]] QString NormalizeQuery(QString query) {
	query = query.trimmed();
	static const auto link = QRegularExpression(
		u"^(?:https?://)?(?:t\\.me|telegram\\.me)/([^/?#]+)"_q,
		QRegularExpression::CaseInsensitiveOption);
	if (const auto match = link.match(query); match.hasMatch()) {
		query = match.captured(1);
	}
	if (query.startsWith(u"@"_q)) {
		query = query.mid(1);
	}
	return query;
}

[[nodiscard]] QString PeerUsername(not_null<PeerData*> peer) {
	if (const auto user = peer->asUser()) {
		return user->username();
	} else if (const auto channel = peer->asChannel()) {
		return channel->username();
	}
	return QString();
}

[[nodiscard]] QString PeerDescription(not_null<PeerData*> peer) {
	auto lines = QStringList();
	lines.push_back(tr::ayu_UserLookupId(tr::now)
		+ u": "_q
		+ QString::number(peer->id.value & PeerId::kChatTypeMask));
	lines.push_back(tr::ayu_UserLookupName(tr::now)
		+ u": "_q
		+ peer->name());
	const auto username = PeerUsername(peer);
	if (!username.isEmpty()) {
		lines.push_back(tr::ayu_UserLookupUsername(tr::now)
			+ u": @"_q
			+ username);
	}
	if (const auto user = peer->asUser()) {
		if (!user->phone().isEmpty()) {
			lines.push_back(tr::ayu_UserLookupPhone(tr::now)
				+ u": "_q
				+ user->phone());
		}
		if (!user->about().isEmpty()) {
			lines.push_back(tr::ayu_UserLookupBio(tr::now)
				+ u": "_q
				+ user->about());
		}
	}
	return lines.join(u"\n"_q);
}

} // namespace

void Show(not_null<Window::SessionController*> controller) {
	const auto session = &controller->session();
	const auto weak = base::make_weak(controller.get());

	Ui::show(Box([=](not_null<Ui::GenericBox*> box) {
		box->setTitle(tr::ayu_UserLookupTitle(tr::now));
		const auto input = box->addRow(object_ptr<Ui::InputField>(
			box,
			st::defaultInputField,
			tr::ayu_UserLookupPlaceholder()));
		const auto result = box->addRow(object_ptr<Ui::FlatLabel>(
			box,
			rpl::single(QString()),
			st::boxLabel));
		const auto found = std::make_shared<PeerData*>(nullptr);

		const auto setResult = [=](PeerData *peer) {
			*found = peer;
			if (!peer) {
				result->setText(tr::ayu_UserLookupNotFound(tr::now));
			} else {
				result->setText(PeerDescription(not_null(peer)));
			}
		};
		const auto notFound = [=] { setResult(nullptr); };

		const auto showCached = [=](PeerData *peer) {
			if (peer) {
				setResult(peer);
				return true;
			}
			return false;
		};

		const auto resolveUsername = [=](const QString &username) {
			if (const auto peer = session->data().peerByUsername(username)) {
				setResult(peer);
				return;
			}
			session->api().request(MTPcontacts_ResolveUsername(
				MTP_flags(0),
				MTP_string(username),
				MTP_string()
			)).done([=](const MTPcontacts_ResolvedPeer &resultData) {
				resultData.match([&](const MTPDcontacts_resolvedPeer &data) {
					session->data().processUsers(data.vusers());
					session->data().processChats(data.vchats());
					const auto peerId = peerFromMTP(data.vpeer());
					if (const auto peer = peerId
						? session->data().peerLoaded(peerId)
						: nullptr) {
						setResult(peer);
					} else {
						notFound();
					}
				});
			}).fail([=] {
				notFound();
			}).send();
		};

		const auto resolveUser = [=](uint64 id) {
			const auto userId = UserId(id);
			if (const auto user = session->data().userLoaded(userId)) {
				setResult(user);
				return;
			}
			session->api().request(MTPusers_GetUsers(
				MTP_vector<MTPInputUser>(
					1,
					MTP_inputUser(MTP_long(id), MTP_long(0)))
			)).done([=](const MTPVector<MTPUser> &users) {
				session->data().processUsers(users);
				if (const auto user = session->data().userLoaded(userId);
					user && user->accessHash()) {
					setResult(user);
				} else {
					notFound();
				}
			}).fail([=] {
				notFound();
			}).send();
		};

		const auto lookup = [=] {
			const auto query = NormalizeQuery(input->getLastText());
			if (query.isEmpty()) {
				notFound();
				return;
			}
			auto ok = false;
			const auto numeric = query.toLongLong(&ok);
			if (!ok) {
				if (query.startsWith(u"+"_q)) {
					notFound();
				} else {
					resolveUsername(query);
				}
				return;
			}
			if (numeric > 0) {
				if (showCached(session->data().userLoaded(UserId(numeric)))
					|| showCached(session->data().channelLoaded(ChannelId(numeric)))) {
					return;
				}
				resolveUser(numeric);
			} else if (numeric < 0) {
				const auto raw = -numeric;
				if (query.startsWith(u"-100"_q)
					&& raw > qint64(1000000000000LL)) {
					const auto channelId = raw - 1000000000000LL;
					if (showCached(session->data().channelLoaded(
							ChannelId(channelId)))) {
						return;
					}
				} else if (showCached(session->data().chatLoaded(ChatId(raw)))) {
					return;
				}
				notFound();
			} else {
				notFound();
			}
		};

		box->addButton(tr::ayu_UserLookupFind(), lookup);
		box->setFocusCallback([=] {
			input->setFocusFast();
		});
		input->submits(
		) | rpl::on_next([=](auto) {
			lookup();
		}, input->lifetime());

		box->addButton(tr::ayu_UserLookupOpenProfile(), [=] {
			if (const auto peer = *found) {
				box->closeBox();
				if (const auto strong = weak.get()) {
					strong->showPeerInfo(peer);
				}
			}
		});
		box->addButton(tr::ayu_UserLookupOpenChat(), [=] {
			if (const auto peer = *found) {
				box->closeBox();
				if (const auto strong = weak.get()) {
					strong->showPeerHistory(peer);
				}
			}
		});
		box->addButton(tr::lng_close(), [=] {
			box->closeBox();
		});
	}));
}

} // namespace UserLookup
