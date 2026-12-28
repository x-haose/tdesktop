/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "boxes/about_box.h"

#include "ai_bridge/ai_bridge_updater.h"
#include "base/platform/base_platform_info.h"
#include "lang/lang_instance.h"
#include <QtGui/QDesktopServices>
#include "core/application.h"
#include "core/file_utilities.h"
#include "core/update_channel.h"
#include "core/update_checker.h"
#include "core/version.h"
#include "lang/lang_keys.h"
#include "ui/boxes/confirm_box.h"
#include "ui/text/text_utilities.h"
#include "ui/widgets/buttons.h"
#include "ui/wrap/vertical_layout.h"
#include "ui/painter.h"
#include "ui/rect.h"
#include "ui/vertical_list.h"

#include "styles/style_boxes.h"
#include "styles/style_channel_earn.h"
#include "styles/style_chat.h"
#include "styles/style_dialogs.h"
#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"
#include "styles/style_premium.h"
#include "styles/style_settings.h"

#include <QtGui/QGuiApplication>
#include <QtGui/QClipboard>

namespace {

rpl::producer<TextWithEntities> Text1() {
	return tr::lng_about_text1(
		lt_api_link,
		tr::lng_about_text1_api(tr::url(u"https://core.telegram.org/api"_q)),
		tr::marked);
}

rpl::producer<TextWithEntities> Text2() {
	return tr::lng_about_text2(
		lt_gpl_link,
		rpl::single(tr::link(
			"GNU GPL",
			"https://github.com/x-haose/tdesktop/blob/custom/LICENSE")),
		lt_github_link,
		rpl::single(tr::link(
			"GitHub (x-haose/tdesktop)",
			"https://github.com/x-haose/tdesktop")),
		tr::marked);
}

rpl::producer<TextWithEntities> Text3() {
	return tr::lng_about_text3(
		lt_faq_link,
		tr::lng_about_text3_faq(tr::url(telegramFaqLink())),
		tr::marked);
}

} // namespace

void AboutBox(not_null<Ui::GenericBox*> box) {
	box->setTitle(u"Telegram Desktop AI"_q);

	auto layout = box->verticalLayout();

	const auto aiVerText = u"%1 (%2)"_q.arg(
		AiBridge::CurrentReleaseTag(),
		currentVersionText());
	const auto version = layout->add(
		object_ptr<Ui::LinkButton>(
			box,
			aiVerText,
			st::aboutVersionLink),
		QMargins(
			st::boxRowPadding.left(),
			-st::lineWidth * 3,
			st::boxRowPadding.right(),
			st::boxRowPadding.bottom()));
	version->setClickedCallback([=] {
		File::OpenUrl(AiBridge::ReleasesPageUrl());
	});

	Ui::AddSkip(layout, st::aboutTopSkip);

	const auto addText = [&](rpl::producer<TextWithEntities> text) {
		const auto label = layout->add(
			object_ptr<Ui::FlatLabel>(box, std::move(text), st::aboutLabel),
			st::boxRowPadding);
		label->setLinksTrusted();
		Ui::AddSkip(layout, st::aboutSkip);
	};

	const auto langTr = [](
			const QString &zhHans,
			const QString &zhHant,
			const QString &en) {
		const auto id = Lang::Id().toLower();
		const auto base = Lang::GetInstance().baseId().toLower();
		if (id.contains(u"hant"_q) || id.contains(u"tw"_q) || id.contains(u"hk"_q)
			|| base.contains(u"hant"_q) || base.contains(u"tw"_q) || base.contains(u"hk"_q)) {
			return zhHant;
		}
		if (id.startsWith(u"zh"_q) || base.startsWith(u"zh"_q)) {
			return zhHans;
		}
		return en;
	};

	addText(rpl::single(TextWithEntities{
		langTr(
			u"AI 增强自定义版：内嵌单二进制 AI Bridge MCP 服务（41 工具）、全方位中文搜索（拼音/简繁/本地 SQLite FTS5）、无限多账号、智能剪贴板/Markdown 与 GitHub Releases 自动更新。"_q,
			u"AI 增強自訂版：內嵌單檔 AI Bridge MCP 服務（41 工具）、全方位中文搜尋（拼音/簡繁/本機 SQLite FTS5）、無限多帳號、智慧剪貼板/Markdown 與 GitHub Releases 自動更新。"_q,
			u"AI-enhanced custom edition featuring an embedded single-binary AI Bridge MCP Server (41 tools), full Chinese CJK/Pinyin/SQLite FTS5 search, unlimited accounts, smart clipboard/Markdown, and GitHub Releases auto-updater."_q)
	}));
	addText(Text2());
	addText(Text3());

	box->addLeftButton(tr::lng_settings_check_now(), [=] {
		AiBridge::CheckForUpdates(crl::guard(box, [=](AiBridge::UpdateInfo info) {
			box->getDelegate()->show(Box([=](not_null<Ui::GenericBox*> upd) {
				upd->setTitle(tr::lng_settings_version_info());
				const auto statusText = !info.error.isEmpty()
					? langTr(
						u"当前版本：%1\n检查失败：%2"_q,
						u"目前版本：%1\n檢查失敗：%2"_q,
						u"Current: %1\nCheck failed: %2"_q).arg(info.currentTag, info.error)
					: info.updateAvailable
					? langTr(
						u"当前版本：%1\n最新版本：%2\n\n%3"_q,
						u"目前版本：%1\n最新版本：%2\n\n%3"_q,
						u"Current: %1\nLatest: %2\n\n%3"_q).arg(
							info.currentTag,
							info.latestTag,
							info.releaseNotes.left(600))
					: langTr(
						u"当前已是最新版本：%1"_q,
						u"目前已是最新版本：%1"_q,
						u"You are up to date: %1"_q).arg(info.currentTag);
				const auto label = upd->addRow(object_ptr<Ui::FlatLabel>(
					upd,
					rpl::single(statusText),
					st::boxLabel));
				if (info.updateAvailable && !info.assetUrl.isEmpty()) {
					upd->addButton(rpl::single(langTr(
						u"一键下载并安装"_q,
						u"一鍵下載並安裝"_q,
						u"Download & Install"_q)), [=] {
						AiBridge::DownloadAndInstallUpdate(
							info,
							crl::guard(label, [=](int, QString msg) {
								label->setText(msg);
							}),
							crl::guard(upd, [=](bool ok, QString msg) {
								label->setText(msg);
								if (ok) {
									upd->closeBox();
								}
							}));
					});
				}
				upd->addLeftButton(rpl::single(langTr(
					u"打开发布页"_q,
					u"開啟發佈頁"_q,
					u"Open Releases"_q)), [=] {
					QDesktopServices::openUrl(QUrl(
						info.htmlUrl.isEmpty()
							? AiBridge::ReleasesPageUrl()
							: info.htmlUrl));
				});
				upd->addButton(tr::lng_close(), [=] {
					upd->closeBox();
				});
			}));
		}));
	});
	box->addButton(tr::lng_close(), [=] { box->closeBox(); });

	box->setWidth(st::aboutWidth);
}

QString telegramFaqLink() {
	const auto result = u"https://telegram.org/faq"_q;
	const auto langpacked = [&](const char *language) {
		return result + '/' + language;
	};
	const auto current = Lang::Id();
	for (const auto language : { "de", "es", "it", "ko" }) {
		if (current.startsWith(QLatin1String(language))) {
			return langpacked(language);
		}
	}
	if (current.startsWith(u"pt-br"_q)) {
		return langpacked("br");
	}
	return result;
}

namespace {

[[nodiscard]] QString CurrentVersionText(
		bool withCommit,
		bool withArchitecture) {
	auto result = QString::fromLatin1(AppVersionStr);
	if (Core::BuildIsCanary) {
		result += Core::CanaryVersionSuffix();
	} else if (cAlphaVersion()) {
		result += u" alpha %1"_q.arg(cAlphaVersion() % 1000);
	} else if (AppBetaVersion) {
		result += " beta";
	}
	if (withArchitecture && Platform::IsWindows64Bit()) {
		result += " x64";
	} else if (withArchitecture && Platform::IsWindowsARM64()) {
		result += " arm64";
	}
#ifdef _DEBUG
	result += " DEBUG";
#endif
	if (withCommit
		&& Core::BuildIsCanary
		&& Core::CanaryCommitHash[0] != '\0') {
		result += u" \u00B7 "_q + QLatin1String(Core::CanaryCommitHash);
	}
	return result;
}

} // namespace

QString currentVersionText(bool withArchitecture) {
	return CurrentVersionText(true, withArchitecture);
}

QString currentVersionShortText() {
	return CurrentVersionText(false, true);
}

void ArchiveHintBox(
		not_null<Ui::GenericBox*> box,
		bool unarchiveOnNewMessage,
		Fn<void()> onUnarchive) {
	box->setNoContentMargin(true);

	const auto content = box->verticalLayout().get();

	Ui::AddSkip(content);
	Ui::AddSkip(content);
	Ui::AddSkip(content);
	{
		const auto &icon = st::dialogsArchiveUserpic;
		const auto rect = Rect(icon.size() * 2);
		auto owned = object_ptr<Ui::RpWidget>(content);
		owned->resize(rect.size());
		owned->setNaturalWidth(rect.width());
		const auto widget = box->addRow(std::move(owned), style::al_top);
		widget->paintRequest(
		) | rpl::on_next([=] {
			auto p = QPainter(widget);
			auto hq = PainterHighQualityEnabler(p);
			p.setPen(Qt::NoPen);
			p.setBrush(st::activeButtonBg);
			p.drawEllipse(rect);
			icon.paintInCenter(p, rect);
		}, widget->lifetime());
	}
	Ui::AddSkip(content);
	Ui::AddSkip(content);
	box->addRow(
		object_ptr<Ui::FlatLabel>(
			content,
			tr::lng_archive_hint_title(),
			st::boxTitle),
		style::al_top);
	Ui::AddSkip(content);
	Ui::AddSkip(content);
	{
		const auto label = box->addRow(
			object_ptr<Ui::FlatLabel>(
				content,
				(unarchiveOnNewMessage
						? tr::lng_archive_hint_about_unmuted
						: tr::lng_archive_hint_about)(
					lt_link,
					tr::lng_archive_hint_about_link(
						lt_emoji,
						rpl::single(
							Ui::Text::IconEmoji(&st::textMoreIconEmoji)),
						tr::rich
					) | rpl::map([](TextWithEntities text) {
						return tr::link(std::move(text), 1);
					}),
					tr::rich),
				st::channelEarnHistoryRecipientLabel));
		label->resizeToWidth(box->width()
			- rect::m::sum::h(st::boxRowPadding));
		label->setLink(
			1,
			std::make_shared<GenericClickHandler>([=](ClickContext context) {
				if (context.button == Qt::LeftButton) {
					onUnarchive();
				}
			}));
	}
	Ui::AddSkip(content);
	Ui::AddSkip(content);
	Ui::AddSkip(content);
	Ui::AddSkip(content);
	{
		const auto padding = QMargins(
			st::settingsButton.padding.left(),
			st::boxRowPadding.top(),
			st::boxRowPadding.right(),
			st::boxRowPadding.bottom());
		const auto addEntry = [&](
				rpl::producer<QString> title,
				rpl::producer<QString> about,
				const style::icon &icon) {
			const auto top = content->add(
				object_ptr<Ui::FlatLabel>(
					content,
					std::move(title),
					st::channelEarnSemiboldLabel),
				padding);
			Ui::AddSkip(content, st::channelEarnHistoryThreeSkip);
			content->add(
				object_ptr<Ui::FlatLabel>(
					content,
					std::move(about),
					st::channelEarnHistoryRecipientLabel),
				padding);
			const auto left = Ui::CreateChild<Ui::RpWidget>(
				box->verticalLayout().get());
			left->paintRequest(
			) | rpl::on_next([=] {
				auto p = QPainter(left);
				icon.paint(p, 0, 0, left->width());
			}, left->lifetime());
			left->resize(icon.size());
			top->geometryValue(
			) | rpl::on_next([=](const QRect &g) {
				left->moveToLeft(
					(g.left() - left->width()) / 2,
					g.top() + st::channelEarnHistoryThreeSkip);
			}, left->lifetime());
		};
		addEntry(
			tr::lng_archive_hint_section_1(),
			tr::lng_archive_hint_section_1_info(),
			st::menuIconArchive);
		Ui::AddSkip(content);
		Ui::AddSkip(content);
		addEntry(
			tr::lng_archive_hint_section_2(),
			tr::lng_archive_hint_section_2_info(),
			st::menuIconStealth);
		Ui::AddSkip(content);
		Ui::AddSkip(content);
		addEntry(
			tr::lng_archive_hint_section_3(),
			tr::lng_archive_hint_section_3_info(),
			st::menuIconStoriesSavedSection);
		Ui::AddSkip(content);
		Ui::AddSkip(content);
	}
	Ui::AddSkip(content);
	Ui::AddSkip(content);
	Ui::AddSkip(content);
	{
		const auto &st = st::premiumPreviewDoubledLimitsBox;
		box->setStyle(st);
		auto button = object_ptr<Ui::RoundButton>(
			box,
			tr::lng_archive_hint_button(),
			st::defaultActiveButton);
		button->resizeToWidth(box->width()
			- st.buttonPadding.left()
			- st.buttonPadding.left());
		button->setClickedCallback([=] { box->closeBox(); });
		box->addButton(std::move(button));
	}
}

