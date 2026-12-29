/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "settings/sections/settings_advanced.h"

#include "ai_bridge/ai_bridge_installer.h"
#include "ai_bridge/ai_bridge_search_index.h"
#include "ai_bridge/ai_bridge_server.h"
#include "ai_bridge/ai_bridge_settings.h"
#include "ai_bridge/ai_bridge_updater.h"
#include "ai_bridge/ai_bridge_waiter.h"
#include "api/api_global_privacy.h"
#include "apiwrap.h"
#include "base/platform/base_platform_custom_app_icon.h"
#include "base/platform/base_platform_info.h"
#include "base/call_delayed.h"
#include "base/screen_reader_state.h"
#include "boxes/about_box.h"
#include "boxes/auto_download_box.h"
#include "boxes/connection_box.h"
#include "boxes/download_path_box.h"
#include "core/application.h"
#include "core/click_handler_types.h"
#include "core/core_settings.h"
#include "core/file_utilities.h"
#include "core/launcher.h"
#include "core/update_channel.h"
#include "core/update_checker.h"
#include "data/data_auto_download.h"
#include "data/data_session.h"
#include "export/export_manager.h"
#include "info/downloads/info_downloads_widget.h"
#include "info/info_memento.h"
#include "lang/lang_instance.h"
#include "lang/lang_keys.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "main/main_session_settings.h"
#include "mtproto/mtp_instance.h"
#include "platform/platform_specific.h"
#include "settings/sections/settings_chat.h"
#include "settings/sections/settings_local_storage.h"
#include "settings/sections/settings_main.h"
#include "settings/sections/settings_privacy_security.h"
#include "settings/settings_builder.h"
#include "settings/settings_common_session.h"
#include "settings/settings_experimental.h"
#include "settings/settings_power_saving.h"
#include "storage/localstorage.h"
#include "storage/storage_domain.h"
#include "tray.h"
#include "ui/boxes/confirm_box.h"
#include "ui/boxes/single_choice_box.h"
#include "ui/widgets/fields/input_field.h"

#include <QtGui/QClipboard>
#include <QtGui/QDesktopServices>
#include <QtGui/QGuiApplication>
#include "ui/gl/gl_detection.h"
#include "ui/layers/generic_box.h"
#include "ui/platform/ui_platform_window.h"
#include "ui/text/format_values.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/checkbox.h"
#include "ui/widgets/labels.h"
#include "ui/wrap/slide_wrap.h"
#include "ui/wrap/vertical_layout.h"
#include "ui/power_saving.h"
#include "ui/rp_widget.h"
#include "ui/screen_reader_mode.h"
#include "ui/ui_utility.h"
#include "ui/vertical_list.h"
#include "window/window_controller.h"
#include "window/window_saved_windows.h"
#include "window/window_session_controller.h"

#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"
#include "styles/style_settings.h"

#ifdef Q_OS_MACOS
#include "base/platform/mac/base_confirm_quit.h"
#include "platform/mac/window_title_settings_mac.h"
#endif // Q_OS_MACOS

#include "boxes/dictionaries_manager.h"
#include "chat_helpers/spellchecker_common.h"
#include "spellcheck/platform/platform_spellcheck.h"

#include <ksandbox.h>

namespace Settings {
namespace {

using namespace Builder;

#if defined Q_OS_MACOS && !defined OS_MAC_STORE
[[nodiscard]] const QImage &IconMacRound() {
	static const auto result = QImage(u":/gui/art/icon_round512@2x.png"_q);
	return result;
}
#endif // Q_OS_MACOS && !OS_MAC_STORE

void BuildDataStorageSection(SectionBuilder &builder) {
	const auto controller = builder.controller();
	const auto container = builder.container();
	const auto session = builder.session();
	const auto account = &session->account();

	builder.addSkip();
	builder.addSubsectionTitle({
		.id = u"advanced/data_storage"_q,
		.title = tr::lng_settings_data_storage(),
		.keywords = { u"storage"_q, u"data"_q, u"download"_q, u"connection"_q },
	});

	const auto connectionType = [=] {
		const auto transport = account->mtp().dctransport();
		if (!Core::App().settings().proxy().isEnabled()) {
			return transport.isEmpty()
				? tr::lng_connection_auto_connecting(tr::now)
				: tr::lng_connection_auto(tr::now, lt_transport, transport);
		} else {
			return transport.isEmpty()
				? tr::lng_connection_proxy_connecting(tr::now)
				: tr::lng_connection_proxy(tr::now, lt_transport, transport);
		}
	};

	builder.addButton({
		.id = u"advanced/connection_type"_q,
		.title = tr::lng_settings_connection_type(),
		.icon = { &st::menuIconNetwork },
		.label = rpl::merge(
			Core::App().settings().proxy().connectionTypeChanges(),
			tr::lng_connection_auto_connecting() | rpl::to_empty
		) | rpl::map(connectionType),
		.onClick = [=] {
			controller->window().show(
				ProxiesBoxController::CreateOwningBox(account));
		},
		.keywords = { u"connection"_q, u"proxy"_q, u"network"_q, u"vpn"_q },
	});

	const auto showDownloadPath = container
		? container->lifetime().make_state<rpl::variable<bool>>(
			!Core::App().settings().askDownloadPath())
		: nullptr;

	auto downloadLabel = Core::App().settings().downloadPathValue(
	) | rpl::map([](const QString &text) {
		if (text.isEmpty()) {
			return Core::App().canReadDefaultDownloadPath()
				? tr::lng_download_path_default(tr::now)
				: tr::lng_download_path_temp(tr::now);
		} else if (text == FileDialog::Tmp()) {
			return tr::lng_download_path_temp(tr::now);
		}
		return QDir::toNativeSeparators(text);
	});

	builder.addButton({
		.id = u"advanced/download_path"_q,
		.title = tr::lng_download_path(),
		.icon = { &st::menuIconShowInFolder },
		.label = std::move(downloadLabel),
		.onClick = [=] {
			controller->show(Box<DownloadPathBox>(controller));
		},
		.keywords = { u"download"_q, u"path"_q, u"folder"_q },
		.shown = showDownloadPath
			? showDownloadPath->value()
			: rpl::single(true) | rpl::type_erased,
	});

	builder.addButton({
		.id = u"advanced/storage"_q,
		.title = tr::lng_settings_manage_local_storage(),
		.icon = { &st::menuIconStorage },
		.onClick = [=] {
			controller->showSettings(LocalStorageId());
		},
		.keywords = { u"storage"_q, u"cache"_q, u"local"_q },
	});

	builder.addButton({
		.id = u"advanced/downloads"_q,
		.title = tr::lng_downloads_section(),
		.icon = { &st::menuIconDownload },
		.onClick = [=] {
			if (controller) {
				controller->showSection(
					Info::Downloads::Make(controller->session().user()));
			}
		},
		.keywords = { u"downloads"_q, u"files"_q },
	});

	const auto askDownloadPath = builder.addButton({
		.id = u"advanced/ask_download"_q,
		.title = tr::lng_download_path_ask(),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(Core::App().settings().askDownloadPath()),
		.keywords = { u"download"_q, u"path"_q, u"ask"_q },
	});

	if (askDownloadPath) {
		askDownloadPath->toggledValue(
		) | rpl::filter([](bool checked) {
			return (checked != Core::App().settings().askDownloadPath());
		}) | rpl::on_next([=](bool checked) {
			Core::App().settings().setAskDownloadPath(checked);
			Core::App().saveSettingsDelayed();
			if (showDownloadPath) {
				*showDownloadPath = !checked;
			}
		}, askDownloadPath->lifetime());
	}

	builder.addSkip(st::settingsCheckboxesSkip);
}

void BuildAutoDownloadSection(SectionBuilder &builder) {
	const auto controller = builder.controller();
	const auto container = builder.container();
	const auto session = builder.session();
	builder.addDivider();
	builder.addSkip();
	builder.addSubsectionTitle({
		.id = u"advanced/auto_download"_q,
		.title = tr::lng_media_auto_settings(),
		.keywords = { u"auto"_q, u"download"_q, u"media"_q },
	});

	using Source = Data::AutoDownload::Source;

	struct State {
		rpl::event_stream<> changes;
	};
	const auto state = container
		? container->lifetime().make_state<State>()
		: nullptr;
	const auto shouldBeChecked = [=](Source source) {
		return HasEnabledTypes(session->settings().autoDownload(), source);
	};
	const auto add = [&](
			QString id,
			rpl::producer<QString> title,
			const style::icon *icon,
			Source source,
			QStringList keywords) {
		const auto row = builder.addButton({
			.id = std::move(id),
			.title = std::move(title),
			.icon = { icon },
			.onClick = [=] {
				auto box = Box<AutoDownloadBox>(session, source);
				box->boxClosing() | rpl::on_next(crl::guard(container, [=] {
					state->changes.fire({});
				}), box->lifetime());
				controller->show(std::move(box));
			},
			.keywords = std::move(keywords),
		});
		if (!row) {
			return;
		}
		const auto [toggle, checkView] = AddSeparatedToggle(
			row,
			st::settingsButton,
			shouldBeChecked(source));
		state->changes.events() | rpl::on_next([=] {
			checkView->setChecked(shouldBeChecked(source), anim::type::normal);
		}, row->lifetime());
		toggle->clicks() | rpl::on_next([=] {
			auto &data = session->settings().autoDownload();
			const auto enable = !checkView->checked();
			if (enable) {
				SetDefaultsForSource(data, source);
				session->data().photoLoadSettingsChanged();
				session->data().documentLoadSettingsChanged();
			} else {
				SetDisabledForSource(data, source);
				session->data().checkPlayingAnimations();
			}
			session->saveSettingsDelayed();
			state->changes.fire({});
		}, toggle->lifetime());
	};

	add(
		u"advanced/auto_download_private"_q,
		tr::lng_media_auto_in_private(),
		&st::menuIconProfile,
		Source::User,
		{ u"auto"_q, u"download"_q, u"private"_q, u"media"_q });
	add(
		u"advanced/auto_download_groups"_q,
		tr::lng_media_auto_in_groups(),
		&st::menuIconGroups,
		Source::Group,
		{ u"auto"_q, u"download"_q, u"groups"_q, u"media"_q });
	add(
		u"advanced/auto_download_channels"_q,
		tr::lng_media_auto_in_channels(),
		&st::menuIconChannel,
		Source::Channel,
		{ u"auto"_q, u"download"_q, u"channels"_q, u"media"_q });

	builder.addSkip(st::settingsCheckboxesSkip);
}

void BindTitleChatNameCheckbox(not_null<Ui::Checkbox*> checkbox) {
	const auto settings = &Core::App().settings();
	settings->windowTitleContentChanges(
	) | rpl::on_next([=](Core::WindowTitleContent content) {
		checkbox->setChecked(
			!content.hideChatName,
			Ui::Checkbox::NotifyAboutChange::DontNotify);
	}, checkbox->lifetime());
	checkbox->checkedChanges() | rpl::on_next([=](bool checked) {
		auto updated = settings->windowTitleContent();
		if (checked == updated.hideChatName) {
			updated.hideChatName = !checked;
			settings->setWindowTitleContent(updated);
			Core::App().saveSettingsDelayed();
		}
	}, checkbox->lifetime());
}

#ifdef Q_OS_MACOS
void BindTitleChatIconCheckbox(not_null<Ui::Checkbox*> checkbox) {
	Platform::WindowTitleCustomizationChanges() | rpl::on_next([=] {
		checkbox->setChecked(
			Platform::WindowTitleChatIconShown(),
			Ui::Checkbox::NotifyAboutChange::DontNotify);
	}, checkbox->lifetime());
	checkbox->checkedChanges() | rpl::on_next([](bool checked) {
		Platform::SetWindowTitleChatIconShown(checked);
	}, checkbox->lifetime());
}
#endif // Q_OS_MACOS

void BuildWindowTitleSection(SectionBuilder &builder) {
	const auto settings = &Core::App().settings();

	builder.addDivider();
	builder.addSkip();
	builder.addSubsectionTitle({
		.id = u"advanced/window_title"_q,
		.title = tr::lng_settings_window_system(),
		.keywords = { u"window"_q, u"title"_q, u"frame"_q },
	});

	const auto content = [=] {
		return settings->windowTitleContent();
	};

	const auto showChatName = builder.addCheckbox({
		.id = u"advanced/title_chat_name"_q,
		.title = tr::lng_settings_title_chat_name(),
		.checked = !content().hideChatName,
		.keywords = { u"title"_q, u"chat"_q, u"name"_q },
	});
	if (showChatName) {
		BindTitleChatNameCheckbox(showChatName);
	}

#ifdef Q_OS_MACOS
	if (const auto icon = builder.addCheckbox({
		.id = u"advanced/title_chat_icon"_q,
		.title = tr::lng_settings_title_chat_icon(),
		.checked = Platform::WindowTitleChatIconShown(),
		.keywords = { u"title"_q, u"chat"_q, u"icon"_q, u"photo"_q },
	})) {
		BindTitleChatIconCheckbox(icon);
	}
#endif // Q_OS_MACOS

	const auto showAccountName = (Core::App().domain().accountsAuthedCount() > 1)
		? builder.addCheckbox({
			.id = u"advanced/title_account_name"_q,
			.title = tr::lng_settings_title_account_name(),
			.checked = !content().hideAccountName,
			.keywords = { u"title"_q, u"account"_q, u"name"_q },
		})
		: nullptr;
	if (showAccountName) {
		showAccountName->checkedChanges(
		) | rpl::filter([=](bool checked) {
			return (checked == content().hideAccountName);
		}) | rpl::on_next([=](bool checked) {
			auto updated = content();
			updated.hideAccountName = !checked;
			settings->setWindowTitleContent(updated);
			Core::App().saveSettingsDelayed();
		}, showAccountName->lifetime());
	}

	const auto showTotalUnread = builder.addCheckbox({
		.id = u"advanced/title_total_unread"_q,
		.title = tr::lng_settings_title_total_count(),
		.checked = !content().hideTotalUnread,
		.keywords = { u"title"_q, u"unread"_q, u"count"_q, u"badge"_q },
	});
	if (showTotalUnread) {
		showTotalUnread->checkedChanges(
		) | rpl::filter([=](bool checked) {
			return (checked == content().hideTotalUnread);
		}) | rpl::on_next([=](bool checked) {
			auto updated = content();
			updated.hideTotalUnread = !checked;
			settings->setWindowTitleContent(updated);
			Core::App().saveSettingsDelayed();
		}, showTotalUnread->lifetime());
	}

	if (Ui::Platform::NativeWindowFrameSupported()) {
		const auto nativeFrame = builder.addCheckbox({
			.id = u"advanced/native_frame"_q,
			.title = Platform::IsWayland()
				? tr::lng_settings_qt_frame()
				: tr::lng_settings_native_frame(),
			.checked = settings->nativeWindowFrame(),
			.keywords = { u"frame"_q, u"native"_q, u"window"_q, u"border"_q },
		});
		if (nativeFrame) {
			nativeFrame->checkedChanges(
			) | rpl::filter([](bool checked) {
				return (checked != Core::App().settings().nativeWindowFrame());
			}) | rpl::on_next([=](bool checked) {
				Core::App().settings().setNativeWindowFrame(checked);
				Core::App().saveSettingsDelayed();
			}, nativeFrame->lifetime());
		}
	}

	builder.addSkip();
}

#if !defined Q_OS_WIN && !defined Q_OS_MACOS
void BuildWindowCloseBehaviorSection(SectionBuilder &builder) {
	using Behavior = Core::Settings::CloseBehavior;

	const auto settings = &Core::App().settings();
	auto shown = Platform::TrayIconSupported()
		? (Core::App().settings().workModeValue(
			) | rpl::map([](Core::Settings::WorkMode mode) {
				return (mode == Core::Settings::WorkMode::WindowOnly);
			}) | rpl::distinct_until_changed() | rpl::type_erased)
		: rpl::producer<bool>(nullptr);

	builder.scope([&] {
		builder.addDivider();
		builder.addSkip();
		builder.addSubsectionTitle({
			.id = u"advanced/window_close"_q,
			.title = tr::lng_settings_window_close(),
			.keywords = { u"close"_q, u"window"_q, u"background"_q, u"quit"_q, u"taskbar"_q, u"minimize"_q },
		});

		builder.add([settings](const WidgetContext &ctx) {
			const auto container = ctx.container.get();
			auto wrap = object_ptr<Ui::VerticalLayout>(container);
			const auto inner = wrap.data();

			const auto group = std::make_shared<Ui::RadioenumGroup<Behavior>>(
				settings->closeBehavior());
			const auto addRadio = [&](Behavior value, const QString &label) {
				inner->add(
					object_ptr<Ui::Radioenum<Behavior>>(
						inner,
						group,
						value,
						label,
						st::settingsSendType),
					st::settingsSendTypePadding);
			};

			addRadio(
				Behavior::RunInBackground,
				tr::lng_settings_run_in_background(tr::now));
			addRadio(
				Behavior::CloseToTaskbar,
				tr::lng_settings_close_to_taskbar(tr::now));
			addRadio(
				Behavior::Quit,
				tr::lng_settings_quit_on_close(tr::now));

			group->value() | rpl::filter([=](Behavior value) {
				return (value != settings->closeBehavior());
			}) | rpl::on_next([=](Behavior value) {
				settings->setCloseBehavior(value);
				Local::writeSettings();
			}, inner->lifetime());

			return SectionBuilder::WidgetToAdd{ .widget = std::move(wrap) };
		});

		builder.addSkip();
	}, std::move(shown));
}
#endif // !Q_OS_WIN && !Q_OS_MACOS

void BuildSystemIntegrationSection(SectionBuilder &builder) {
	const auto controller = builder.controller();
	const auto settings = &Core::App().settings();

	builder.addDivider();
	builder.addSkip();
	builder.addSubsectionTitle({
		.id = u"advanced/system_integration"_q,
		.title = tr::lng_settings_system_integration(),
		.keywords = { u"system"_q, u"tray"_q, u"startup"_q, u"autostart"_q },
	});

	using WorkMode = Core::Settings::WorkMode;

	if (Platform::TrayIconSupported()) {
		const auto trayEnabled = [=] {
			const auto workMode = settings->workMode();
			return (workMode == WorkMode::TrayOnly)
				|| (workMode == WorkMode::WindowAndTray);
		};
		const auto tray = builder.addCheckbox({
			.id = u"advanced/tray"_q,
			.title = tr::lng_settings_workmode_tray(),
			.checked = trayEnabled(),
			.keywords = { u"tray"_q, u"icon"_q, u"system"_q },
		});

		const auto taskbarEnabled = [=] {
			const auto workMode = settings->workMode();
			return (workMode == WorkMode::WindowOnly)
				|| (workMode == WorkMode::WindowAndTray);
		};
		const auto taskbar = Platform::SkipTaskbarSupported()
			? builder.addCheckbox({
				.id = u"advanced/taskbar"_q,
				.title = tr::lng_settings_workmode_window(),
				.checked = taskbarEnabled(),
				.keywords = { u"taskbar"_q, u"window"_q },
			})
			: nullptr;

		const auto monochrome = Platform::HasMonochromeSetting()
			? builder.addCheckbox({
				.id = u"advanced/monochrome_icon"_q,
				.title = tr::lng_settings_monochrome_icon(),
				.checked = settings->trayIconMonochrome(),
				.keywords = { u"monochrome"_q, u"icon"_q, u"tray"_q },
				.shown = tray
					? tray->checkedValue()
					: rpl::single(trayEnabled()),
			})
			: nullptr;

		if (monochrome) {
			monochrome->checkedChanges(
			) | rpl::filter([=](bool value) {
				return (value != settings->trayIconMonochrome());
			}) | rpl::on_next([=](bool value) {
				settings->setTrayIconMonochrome(value);
				Core::App().saveSettingsDelayed();
			}, monochrome->lifetime());
		}

		const auto updateWorkmode = [=] {
			const auto newMode = (tray && tray->checked())
				? ((!taskbar || taskbar->checked())
					? WorkMode::WindowAndTray
					: WorkMode::TrayOnly)
				: WorkMode::WindowOnly;
			if ((newMode == WorkMode::WindowAndTray
				|| newMode == WorkMode::TrayOnly)
				&& settings->workMode() != newMode) {
				cSetSeenTrayTooltip(false);
			}
			settings->setWorkMode(newMode);
			Core::App().saveSettingsDelayed();
		};

		if (tray) {
			tray->checkedChanges(
			) | rpl::filter([=](bool checked) {
				return (checked != trayEnabled());
			}) | rpl::on_next([=](bool checked) {
				if (!checked && taskbar && !taskbar->checked()) {
					taskbar->setChecked(true);
				} else {
					updateWorkmode();
				}
			}, tray->lifetime());
		}

		if (taskbar) {
			taskbar->checkedChanges(
			) | rpl::filter([=](bool checked) {
				return (checked != taskbarEnabled());
			}) | rpl::on_next([=](bool checked) {
				if (!checked && tray && !tray->checked()) {
					tray->setChecked(true);
				} else {
					updateWorkmode();
				}
			}, taskbar->lifetime());
		}
	}

#ifdef Q_OS_MACOS
	const auto warnBeforeQuit = builder.addCheckbox({
		.id = u"advanced/warn_before_quit"_q,
		.title = tr::lng_settings_mac_warn_before_quit(
			lt_text,
			rpl::single(Platform::ConfirmQuit::QuitKeysString())),
		.checked = settings->macWarnBeforeQuit(),
		.keywords = { u"quit"_q, u"warn"_q, u"close"_q },
	});
	if (warnBeforeQuit) {
		warnBeforeQuit->checkedChanges(
		) | rpl::filter([=](bool checked) {
			return (checked != settings->macWarnBeforeQuit());
		}) | rpl::on_next([=](bool checked) {
			settings->setMacWarnBeforeQuit(checked);
			Core::App().saveSettingsDelayed();
		}, warnBeforeQuit->lifetime());
	}

	const auto systemReplace = builder.addCheckbox({
		.id = u"advanced/system_text_replace"_q,
		.title = tr::lng_settings_system_text_replace(),
		.checked = settings->systemTextReplace(),
		.keywords = { u"text"_q, u"replace"_q, u"system"_q },
	});
	if (systemReplace) {
		systemReplace->checkedChanges(
		) | rpl::filter([=](bool checked) {
			return (checked != settings->systemTextReplace());
		}) | rpl::on_next([=](bool checked) {
			settings->setSystemTextReplace(checked);
			Core::App().saveSettingsDelayed();
		}, systemReplace->lifetime());
	}

#ifndef OS_MAC_STORE
	const auto roundIconEnabled = [=] {
		const auto digest = base::Platform::CurrentCustomAppIconDigest();
		return digest && (settings->macRoundIconDigest() == digest);
	};
	const auto roundIcon = builder.addCheckbox({
		.id = u"advanced/round_icon"_q,
		.title = tr::lng_settings_mac_round_icon(),
		.checked = roundIconEnabled(),
		.keywords = { u"icon"_q, u"round"_q, u"dock"_q },
	});
	if (roundIcon) {
		roundIcon->checkedChanges(
		) | rpl::filter([=](bool checked) {
			return (checked != roundIconEnabled());
		}) | rpl::on_next([=](bool checked) {
			const auto digest = checked
				? base::Platform::SetCustomAppIcon(IconMacRound())
				: std::optional<uint64>();
			if (!checked) {
				base::Platform::ClearCustomAppIcon();
			}
			Window::OverrideApplicationIcon(checked ? IconMacRound() : QImage());
			Core::App().refreshApplicationIcon();
			settings->setMacRoundIconDigest(digest);
			Core::App().saveSettings();
		}, roundIcon->lifetime());
	}
#endif // OS_MAC_STORE
#elif defined Q_OS_WIN // Q_OS_MACOS
	using Behavior = Core::Settings::CloseBehavior;

	const auto container = builder.container();
	const auto closeToTaskbarShown = container
		? container->lifetime().make_state<rpl::variable<bool>>(
			!Core::App().tray().has())
		: nullptr;

	if (closeToTaskbarShown) {
		settings->workModeValue(
		) | rpl::on_next([=](WorkMode) {
			*closeToTaskbarShown = !Core::App().tray().has();
		}, container->lifetime());
	}

	const auto closeToTaskbar = builder.addCheckbox({
		.id = u"advanced/close_to_taskbar"_q,
		.title = tr::lng_settings_close_to_taskbar(),
		.checked = settings->closeBehavior() == Behavior::CloseToTaskbar,
		.keywords = { u"close"_q, u"taskbar"_q, u"minimize"_q },
		.shown = closeToTaskbarShown
			? closeToTaskbarShown->value()
			: rpl::single(false),
	});
	if (closeToTaskbar) {
		closeToTaskbar->checkedChanges(
		) | rpl::map([=](bool checked) {
			return checked ? Behavior::CloseToTaskbar : Behavior::Quit;
		}) | rpl::filter([=](Behavior value) {
			return (settings->closeBehavior() != value);
		}) | rpl::on_next([=](Behavior value) {
			settings->setCloseBehavior(value);
			Local::writeSettings();
		}, closeToTaskbar->lifetime());
	}
#endif // Q_OS_MACOS || Q_OS_WIN

	if (Platform::AutostartSupported()) {
		const auto minimizedToggled = [=] {
			// Starting hidden must not conceal a verified launch lock.
			return cStartMinimized()
				&& controller
				&& !controller->session().domain().local().hasLocalPasscode();
		};

		const auto autostart = builder.addCheckbox({
			.id = u"advanced/autostart"_q,
			.title = tr::lng_settings_auto_start(),
			.checked = cAutoStart(),
			.keywords = { u"autostart"_q, u"startup"_q, u"boot"_q },
		});

		const auto minimized = builder.addCheckbox({
			.id = u"advanced/start_minimized"_q,
			.title = tr::lng_settings_start_min(),
			.checked = minimizedToggled(),
			.keywords = { u"minimized"_q, u"startup"_q, u"hidden"_q },
			.shown = autostart
				? autostart->checkedValue()
				: rpl::single(cAutoStart()),
		});

		if (autostart) {
			autostart->checkedChanges(
			) | rpl::filter([](bool checked) {
				return (checked != cAutoStart());
			}) | rpl::on_next([=](bool checked) {
				const auto weak = base::make_weak(controller);
				cSetAutoStart(checked);
				Platform::AutostartToggle(checked, crl::guard(autostart, [=](
						bool enabled) {
					if (checked && !enabled && weak) {
						weak->window().showToast(
							Lang::Hard::AutostartEnableError());
					}
					Ui::PostponeCall(autostart, [=] {
						autostart->setChecked(enabled);
					});
					if (enabled || !minimized || !minimized->checked()) {
						Local::writeSettings();
					} else if (minimized) {
						minimized->setChecked(false);
					}
				}));
			}, autostart->lifetime());

			if (controller) {
				Platform::AutostartRequestStateFromSystem(crl::guard(
					controller,
					[=](bool enabled) { autostart->setChecked(enabled); }));
			}
		}

		if (minimized && controller) {
			minimized->checkedChanges(
			) | rpl::filter([=](bool checked) {
				return (checked != minimizedToggled());
			}) | rpl::on_next([=](bool checked) {
				// Refuse a verified launch lock, as the checkbox does.
				if (controller->session().domain().local().hasLocalPasscode()) {
					minimized->setChecked(false);
					controller->show(Ui::MakeInformBox(
						tr::lng_error_start_minimized_passcoded()));
				} else {
					cSetStartMinimized(checked);
					Local::writeSettings();
				}
			}, minimized->lifetime());

			controller->session().domain().local().localPasscodeChanged(
			) | rpl::on_next([=] {
				minimized->setChecked(minimizedToggled());
			}, minimized->lifetime());
		}
	}

	const auto restoreWindows = builder.addCheckbox({
		.id = u"advanced/restore_windows"_q,
		.title = tr::lng_settings_restore_windows(),
		.checked = Core::App().savedWindows()->restoreOnLaunch(),
		.keywords = {
			u"restore"_q,
			u"windows"_q,
			u"launch"_q,
			u"startup"_q,
			u"reopen"_q,
			u"session"_q,
		},
	});
	if (restoreWindows) {
		restoreWindows->checkedChanges(
		) | rpl::filter([=](bool checked) {
			return (checked != Core::App().savedWindows()->restoreOnLaunch());
		}) | rpl::on_next([=](bool checked) {
			Core::App().savedWindows()->setRestoreOnLaunch(checked);
		}, restoreWindows->lifetime());
	}

	if (Platform::IsWindows() && !Platform::IsWindowsStoreBuild()) {
		const auto sendto = builder.addCheckbox({
			.id = u"advanced/sendto"_q,
			.title = tr::lng_settings_add_sendto(),
			.checked = cSendToMenu(),
			.keywords = { u"sendto"_q, u"send"_q, u"menu"_q, u"context"_q },
		});
		if (sendto) {
			sendto->checkedChanges(
			) | rpl::filter([](bool checked) {
				return (checked != cSendToMenu());
			}) | rpl::on_next([](bool checked) {
				cSetSendToMenu(checked);
				psSendToMenu(checked);
				Local::writeSettings();
			}, sendto->lifetime());
		}
	}

	builder.addSkip();
}

#ifdef DESKTOP_APP_USE_ANGLE
void BuildANGLEOption(SectionBuilder &builder) {
	const auto controller = builder.controller();
	using ANGLE = Ui::GL::ANGLE;

	const auto options = std::vector{
		tr::lng_settings_angle_backend_auto(tr::now),
		tr::lng_settings_angle_backend_d3d11(tr::now),
		tr::lng_settings_angle_backend_d3d9(tr::now),
		tr::lng_settings_angle_backend_d3d11on12(tr::now),
		tr::lng_settings_angle_backend_disabled(tr::now),
	};
	const auto disabled = int(options.size()) - 1;
	const auto backendIndex = [=] {
		if (Core::App().settings().disableOpenGL()) {
			return disabled;
		} else switch (Ui::GL::CurrentANGLE()) {
		case ANGLE::Auto: return 0;
		case ANGLE::D3D11: return 1;
		case ANGLE::D3D9: return 2;
		case ANGLE::D3D11on12: return 3;
		}
		Unexpected("Ui::GL::CurrentANGLE value in BuildANGLEOption.");
	}();

	builder.addButton({
		.id = u"advanced/angle_backend"_q,
		.title = tr::lng_settings_angle_backend(),
		.st = &st::settingsButtonNoIcon,
		.label = rpl::single(options[backendIndex]),
		.onClick = [=] {
			controller->show(Box([=](not_null<Ui::GenericBox*> box) {
				const auto save = [=](int index) {
					if (index == backendIndex) {
						return;
					}
					const auto confirmed = [=] {
						const auto nowDisabled = (index == disabled);
						if (!nowDisabled) {
							Ui::GL::ChangeANGLE([&] {
								switch (index) {
								case 0: return ANGLE::Auto;
								case 1: return ANGLE::D3D11;
								case 2: return ANGLE::D3D9;
								case 3: return ANGLE::D3D11on12;
								}
								Unexpected("Index in BuildANGLEOption.");
							}());
						}
						const auto wasDisabled = (backendIndex == disabled);
						if (nowDisabled != wasDisabled) {
							Core::App().settings().setDisableOpenGL(nowDisabled);
							Local::writeSettings();
						}
						Core::Restart();
					};
					controller->show(Ui::MakeConfirmBox({
						.text = tr::lng_settings_need_restart(),
						.confirmed = confirmed,
						.confirmText = tr::lng_settings_restart_now(),
					}));
				};
				SingleChoiceBox(box, {
					.title = tr::lng_settings_angle_backend(),
					.options = options,
					.initialSelection = backendIndex,
					.callback = save,
				});
			}));
		},
		.keywords = { u"angle"_q, u"opengl"_q, u"d3d"_q, u"graphics"_q },
	});
}
#else
void BuildOpenGLOption(SectionBuilder &builder) {
	const auto controller = builder.controller();
	const auto opengl = builder.addButton({
		.id = u"advanced/opengl"_q,
		.title = tr::lng_settings_enable_opengl(),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(!Core::App().settings().disableOpenGL()),
		.keywords = { u"opengl"_q, u"graphics"_q, u"gpu"_q },
	});

	if (opengl) {
		opengl->toggledValue(
		) | rpl::filter([](bool enabled) {
			return (enabled == Core::App().settings().disableOpenGL());
		}) | rpl::on_next([=](bool enabled) {
			const auto confirmed = crl::guard(opengl, [=] {
				Core::App().settings().setDisableOpenGL(!enabled);
				Local::writeSettings();
				Core::Restart();
			});
			controller->show(Ui::MakeConfirmBox({
				.text = tr::lng_settings_need_restart(),
				.confirmed = confirmed,
				.confirmText = tr::lng_settings_restart_now(),
			}));
		}, opengl->lifetime());
	}
}
#endif

void BuildPerformanceSection(SectionBuilder &builder) {
	const auto controller = builder.controller();
	builder.addDivider();
	builder.addSkip();
	builder.addSubsectionTitle({
		.id = u"advanced/performance"_q,
		.title = tr::lng_settings_performance(),
		.keywords = { u"performance"_q, u"power"_q, u"graphics"_q, u"hardware"_q },
	});

	builder.addButton({
		.id = u"advanced/power_saving"_q,
		.title = tr::lng_settings_power_menu(),
		.st = &st::settingsButtonNoIcon,
		.onClick = [=] {
			controller->window().show(Box(PowerSavingBox, PowerSaving::Flags()));
		},
		.keywords = { u"power"_q, u"saving"_q, u"battery"_q, u"animation"_q },
	});

	const auto hwAccel = builder.addButton({
		.id = u"advanced/hw_accel"_q,
		.title = tr::lng_settings_enable_hwaccel(),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(
			Core::App().settings().hardwareAcceleratedVideo()),
		.keywords = { u"hardware"_q, u"acceleration"_q, u"video"_q },
	});

	if (hwAccel) {
		hwAccel->toggledValue(
		) | rpl::filter([](bool enabled) {
			return (enabled !=
				Core::App().settings().hardwareAcceleratedVideo());
		}) | rpl::on_next([=](bool enabled) {
			Core::App().settings().setHardwareAcceleratedVideo(enabled);
			Core::App().saveSettingsDelayed();
		}, hwAccel->lifetime());
	}

#ifdef DESKTOP_APP_USE_ANGLE
	BuildANGLEOption(builder);
#else
	if constexpr (!Platform::IsMac()) {
		BuildOpenGLOption(builder);
	}
#endif

	builder.addSkip();
}

void BuildSpellcheckerSection(SectionBuilder &builder) {
	const auto controller = builder.controller();
	const auto session = builder.session();
	const auto settings = &Core::App().settings();
	const auto isSystem = Platform::Spellchecker::IsSystemSpellchecker();

	builder.addDivider();
	builder.addSkip();
	builder.addSubsectionTitle({
		.id = u"advanced/spellchecker"_q,
		.title = tr::lng_settings_spellchecker(),
		.keywords = { u"spellcheck"_q, u"spelling"_q, u"dictionary"_q },
	});

	const auto spellchecker = builder.addButton({
		.id = u"advanced/spellchecker_toggle"_q,
		.title = isSystem
			? tr::lng_settings_system_spellchecker()
			: tr::lng_settings_custom_spellchecker(),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(settings->spellcheckerEnabled()),
		.keywords = { u"spellcheck"_q, u"spelling"_q, u"dictionary"_q },
	});

	if (spellchecker) {
		spellchecker->toggledValue(
		) | rpl::filter([=](bool enabled) {
			return (enabled != settings->spellcheckerEnabled());
		}) | rpl::on_next([=](bool enabled) {
			settings->setSpellcheckerEnabled(enabled);
			Core::App().saveSettingsDelayed();
		}, spellchecker->lifetime());
	}

	if (!isSystem) {
		builder.scope([&] {
			const auto autoDownload = builder.addButton({
				.id = u"advanced/auto_download_dictionaries"_q,
				.title = tr::lng_settings_auto_download_dictionaries(),
				.st = &st::settingsButtonNoIcon,
				.toggled = rpl::single(settings->autoDownloadDictionaries()),
				.keywords = { u"dictionary"_q, u"download"_q, u"spellcheck"_q },
			});

			if (autoDownload) {
				autoDownload->toggledValue(
				) | rpl::filter([=](bool enabled) {
					return (enabled != settings->autoDownloadDictionaries());
				}) | rpl::on_next([=](bool enabled) {
					settings->setAutoDownloadDictionaries(enabled);
					Core::App().saveSettingsDelayed();
				}, autoDownload->lifetime());
			}

			builder.addButton({
				.id = u"advanced/manage_dictionaries"_q,
				.title = tr::lng_settings_manage_dictionaries(),
				.st = &st::settingsButtonNoIcon,
				.label = Spellchecker::ButtonManageDictsState(session),
				.onClick = [=] {
					controller->show(Box<Ui::ManageDictionariesBox>(session));
				},
				.keywords = { u"dictionary"_q, u"manage"_q, u"spellcheck"_q },
			});
		}, spellchecker ? spellchecker->toggledValue() : nullptr);
	}

	builder.addSkip();
}

void ShowDownloadProgress(
		not_null<rpl::event_stream<QString>*> texts,
		not_null<rpl::event_stream<bool>*> downloading,
		int64 ready,
		int64 total,
		bool preferPercent) {
	const auto formatted = [&] {
		if (!preferPercent) {
			return Ui::FormatDownloadText(ready, total);
		}
		const auto percent = (total > 0)
			? std::clamp((ready * 100) / float64(total), 0., 100.)
			: 0.;
		auto result = QString::number(percent, 'f', 2);
		if (result.contains('.')) {
			while (result.endsWith('0')) {
				result.chop(1);
			}
			if (result.endsWith('.')) {
				result.chop(1);
			}
		}
		return result + '%';
	}();
	texts->fire(tr::lng_settings_downloading_update(
		tr::now,
		lt_progress,
		formatted));
	downloading->fire(true);
}

void SetDefaultStatus(
		const Core::UpdateChecker &checker,
		not_null<rpl::event_stream<QString>*> texts,
		not_null<rpl::event_stream<bool>*> downloading,
		not_null<Ui::SettingsButton*> update,
		const QString &version) {
	using State = Core::UpdateChecker::State;
	const auto state = checker.state();
	switch (state) {
	case State::Download:
		ShowDownloadProgress(
			texts,
			downloading,
			checker.already(),
			checker.size(),
			checker.percent());
		break;
	case State::Ready:
		texts->fire(tr::lng_settings_update_ready(tr::now));
		update->show();
		break;
	default:
		texts->fire_copy(version);
		break;
	}
}

void SubscribeToUpdateChecker(
		const Core::UpdateChecker &checker,
		not_null<Ui::SlideWrap<Ui::VerticalLayout>*> options,
		not_null<rpl::event_stream<QString>*> texts,
		not_null<rpl::event_stream<bool>*> downloading,
		not_null<Ui::SettingsButton*> update) {
	checker.checking() | rpl::on_next([=] {
		options->setAttribute(Qt::WA_TransparentForMouseEvents);
		texts->fire(tr::lng_settings_update_checking(tr::now));
		downloading->fire(false);
	}, options->lifetime());
	checker.isLatest() | rpl::on_next([=] {
		options->setAttribute(Qt::WA_TransparentForMouseEvents, false);
		texts->fire(tr::lng_settings_latest_installed(tr::now));
		downloading->fire(false);
	}, options->lifetime());
	checker.progress(
	) | rpl::on_next([=](Core::UpdateChecker::Progress progress) {
		ShowDownloadProgress(
			texts,
			downloading,
			progress.already,
			progress.size,
			progress.percent);
	}, options->lifetime());
	checker.failed() | rpl::on_next([=] {
		options->setAttribute(Qt::WA_TransparentForMouseEvents, false);
		texts->fire(tr::lng_settings_update_fail(tr::now));
		downloading->fire(false);
	}, options->lifetime());
	checker.ready() | rpl::on_next([=] {
		options->setAttribute(Qt::WA_TransparentForMouseEvents, false);
		texts->fire(tr::lng_settings_update_ready(tr::now));
		update->show();
		downloading->fire(false);
	}, options->lifetime());
}

[[nodiscard]] QString AiBridgeTr(
	const QString &zhHans,
	const QString &zhHant,
	const QString &en);

void BuildUpdateSection(SectionBuilder &builder, bool atTop) {
	if (!HasUpdate()) {
		// Native "Version and Updates" section backed by our custom fork's
		// GitHub Releases updater (official tdesktop updater is disabled so it
		// can never overwrite our custom build with stock Telegram).
		const auto controller = builder.controller();
		if (!controller) {
			return;
		}
		if (!atTop) {
			builder.addDivider();
		}
		builder.addSkip();
		builder.addSubsectionTitle({
			.id = u"advanced/version"_q,
			.title = tr::lng_settings_version_info(),
			.keywords = { u"version"_q, u"update"_q, u"check"_q, u"github"_q, u"版本"_q, u"更新"_q },
		});

		const auto autoToggle = builder.addButton({
			.id = u"advanced/auto_update"_q,
			.title = tr::lng_settings_update_automatically(),
			.st = &st::settingsButtonNoIcon,
			.toggled = rpl::single(cAutoUpdate()),
			.keywords = { u"update"_q, u"automatic"_q, u"version"_q, u"自动更新"_q, u"自動更新"_q },
		});
		if (autoToggle) {
			autoToggle->toggledValue(
			) | rpl::filter([](bool checked) {
				return (checked != cAutoUpdate());
			}) | rpl::on_next([](bool checked) {
				cSetAutoUpdate(checked);
				Local::writeSettings();
				if (checked) {
					AiBridge::CheckForUpdates();
				}
			}, autoToggle->lifetime());
		}

		const auto updateLabel = [] {
			const auto info = AiBridge::LatestUpdateInfo();
			if (info.checking) {
				return AiBridgeTr(u"检查中..."_q, u"檢查中..."_q, u"Checking..."_q);
			} else if (info.downloading) {
				return AiBridgeTr(
					u"后台下载中 %1%"_q,
					u"背景下載中 %1%"_q,
					u"Downloading %1%"_q).arg(info.downloadPercent);
			} else if (info.readyToInstall && !info.latestTag.isEmpty()) {
				return AiBridgeTr(
					u"%1 已就绪（点击重启）"_q,
					u"%1 已就緒（點擊重啟）"_q,
					u"%1 ready (restart)"_q).arg(info.latestTag);
			} else if (info.updateAvailable && !info.latestTag.isEmpty()) {
				return AiBridgeTr(
					u"发现新版 %1"_q,
					u"發現新版 %1"_q,
					u"Update %1"_q).arg(info.latestTag);
			}
			return info.currentTag;
		};
		builder.addButton({
			.id = u"advanced/check_update"_q,
			.title = tr::lng_settings_check_now(),
			.st = &st::settingsButtonNoIcon,
			.label = rpl::single(rpl::empty)
				| rpl::then(AiBridge::UpdateInfoChanges())
				| rpl::map(updateLabel),
			.onClick = [=] {
				AiBridge::CheckForUpdates([=](AiBridge::UpdateInfo info) {
					controller->show(Box([=](not_null<Ui::GenericBox*> box) {
						box->setTitle(tr::lng_settings_version_info());
						const auto readyHint = info.readyToInstall
							? AiBridgeTr(
								u"\n（安装包已在后台下载并通过 SHA-256 校验，点击立即重启生效）"_q,
								u"\n（安裝包已在背景下載並通過 SHA-256 校驗，點擊立即重啟生效）"_q,
								u"\n(Downloaded & SHA-256 verified in background; click to restart now.)"_q)
							: QString();
						const auto statusText = !info.error.isEmpty()
							? AiBridgeTr(
								u"当前版本：%1\n检查失败：%2"_q,
								u"目前版本：%1\n檢查失敗：%2"_q,
								u"Current: %1\nCheck failed: %2"_q).arg(info.currentTag, info.error)
							: info.updateAvailable
							? AiBridgeTr(
								u"当前版本：%1\n最新版本：%2%3\n\n%4"_q,
								u"目前版本：%1\n最新版本：%2%3\n\n%4"_q,
								u"Current: %1\nLatest: %2%3\n\n%4"_q).arg(
									info.currentTag,
									info.latestTag,
									readyHint,
									info.releaseNotes.left(600))
							: AiBridgeTr(
								u"当前已是最新版本：%1"_q,
								u"目前已是最新版本：%1"_q,
								u"You are up to date: %1"_q).arg(info.currentTag);
						const auto label = box->addRow(object_ptr<Ui::FlatLabel>(
							box,
							rpl::single(statusText),
							st::boxLabel));
						if (info.updateAvailable && !info.assetUrl.isEmpty()) {
							box->addButton(rpl::single(info.readyToInstall
								? AiBridgeTr(
									u"立即重启并更新"_q,
									u"立即重啟並更新"_q,
									u"Restart to Update"_q)
								: AiBridgeTr(
									u"一键下载并安装"_q,
									u"一鍵下載並安裝"_q,
									u"Download & Install"_q)), [=] {
								AiBridge::DownloadAndInstallUpdate(
									info,
									crl::guard(label, [=](int, QString msg) {
										label->setText(msg);
									}),
									crl::guard(box, [=](bool ok, QString msg) {
										label->setText(msg);
										controller->showToast(msg);
										if (ok) {
											box->closeBox();
										}
									}));
							});
						}
						box->addLeftButton(rpl::single(AiBridgeTr(
							u"打开发布页"_q,
							u"開啟發佈頁"_q,
							u"Open Releases"_q)), [=] {
							QDesktopServices::openUrl(QUrl(
								info.htmlUrl.isEmpty()
									? AiBridge::ReleasesPageUrl()
									: info.htmlUrl));
						});
						box->addButton(tr::lng_close(), [=] {
							box->closeBox();
						});
					}));
				}, true);
			},
			.keywords = { u"update"_q, u"check"_q, u"version"_q, u"release"_q, u"github"_q, u"更新"_q, u"版本"_q },
		});

		builder.addButton({
			.id = u"advanced/update_channel"_q,
			.title = rpl::single(AiBridgeTr(
				u"订阅更新通知频道（秒级推送）"_q,
				u"訂閱更新通知頻道（秒級推播）"_q,
				u"Subscribe to Update Channel (Instant Push)"_q)),
			.st = &st::settingsButtonNoIcon,
			.label = rpl::single(u"@"_q + AiBridge::UpdateChannelUsername()),
			.onClick = [=] {
				UrlClickHandler::Open(AiBridge::UpdateChannelUrl());
			},
			.keywords = { u"update"_q, u"channel"_q, u"push"_q, u"频道"_q, u"頻道"_q, u"推送"_q, u"推播"_q },
		});

		builder.addSkip();
		if (atTop) {
			builder.addDivider();
		}
		return;
	}
	const auto container = builder.container();

	if (!atTop) {
		builder.addDivider();
	}
	builder.addSkip();
	builder.addSubsectionTitle({
		.id = u"advanced/version"_q,
		.title = tr::lng_settings_version_info(),
		.keywords = { u"version"_q, u"update"_q, u"check"_q },
	});

	const auto version = tr::lng_settings_current_version(
		tr::now,
		lt_version,
		currentVersionText());

	const auto texts = container
		? Ui::CreateChild<rpl::event_stream<QString>>(container)
		: nullptr;
	const auto downloading = container
		? Ui::CreateChild<rpl::event_stream<bool>>(container)
		: nullptr;

	const auto toggle = builder.addButton({
		.id = u"advanced/auto_update"_q,
		.title = tr::lng_settings_update_automatically(),
		.st = &st::settingsUpdateToggle,
		.toggled = rpl::single(cAutoUpdate()),
		.keywords = { u"update"_q, u"automatic"_q, u"version"_q },
	});

	if (toggle) {
		const auto label = Ui::CreateChild<Ui::FlatLabel>(
			toggle,
			texts->events(),
			st::settingsUpdateState);

		rpl::combine(
			toggle->widthValue(),
			label->widthValue()
		) | rpl::on_next([=] {
			label->moveToLeft(
				st::settingsUpdateStatePosition.x(),
				st::settingsUpdateStatePosition.y());
		}, label->lifetime());
		label->setAttribute(Qt::WA_TransparentForMouseEvents);
	}

	auto optionsShown = rpl::producer<bool>(nullptr);
	if (toggle) {
		Core::UpdateChecker checker;
		optionsShown = rpl::combine(
			toggle->toggledValue(),
			downloading->events_starting_with(
				checker.state() == Core::UpdateChecker::State::Download)
		) | rpl::map([](bool check, bool downloading) {
			return check && !downloading;
		});
	}
	auto options = (Ui::SlideWrap<Ui::VerticalLayout>*)nullptr;
	auto install = (Ui::SettingsButton*)nullptr;
	auto check = (Ui::SettingsButton*)nullptr;
	builder.scope([&] {
		install = (cAlphaVersion()
			|| Core::BuildIsCanary
			|| KSandbox::isInside())
			? nullptr
			: builder.addButton({
				.id = u"advanced/install_beta"_q,
				.title = tr::lng_settings_install_beta(),
				.st = &st::settingsButtonNoIcon,
				.toggled = rpl::single(cInstallBetaVersion()),
				.keywords = { u"beta"_q, u"update"_q, u"version"_q },
			});

		check = builder.addButton({
			.id = u"advanced/check_update"_q,
			.title = tr::lng_settings_check_now(),
			.st = &st::settingsButtonNoIcon,
			.onClick = [] {
				Core::UpdateChecker checker;
				cSetLastUpdateCheck(0);
				checker.start();
			},
			.keywords = { u"check"_q, u"update"_q, u"version"_q },
		});
	}, std::move(optionsShown), [&](auto wrap) {
		options = wrap;
	});

	if (check && container) {
		const auto update = Ui::CreateChild<Ui::SettingsButton>(
			check,
			tr::lng_update_telegram(),
			st::settingsUpdate);
		update->hide();
		check->widthValue() | rpl::on_next([=](int width) {
			update->resizeToWidth(width);
			update->moveToLeft(0, 0);
		}, update->lifetime());

		toggle->toggledValue(
		) | rpl::filter([](bool toggled) {
			return (toggled != cAutoUpdate());
		}) | rpl::on_next([=](bool toggled) {
			cSetAutoUpdate(toggled);
			Local::writeSettings();
			Core::UpdateChecker checker;
			if (cAutoUpdate()) {
				checker.start();
			} else {
				checker.stop();
				SetDefaultStatus(checker, texts, downloading, update, version);
			}
		}, toggle->lifetime());

		if (install) {
			install->toggledValue(
			) | rpl::filter([](bool toggled) {
				return (toggled != cInstallBetaVersion());
			}) | rpl::on_next([=](bool toggled) {
				cSetInstallBetaVersion(toggled);
				Core::Launcher::Instance().writeInstallBetaVersionsSetting();
				Core::UpdateChecker checker;
				checker.stop();
				if (toggled) {
					cSetLastUpdateCheck(0);
				}
				checker.start();
			}, toggle->lifetime());
		}

		Core::UpdateChecker checker;
		SubscribeToUpdateChecker(checker, options, texts, downloading, update);
		SetDefaultStatus(checker, texts, downloading, update, version);

		update->setClickedCallback([] {
			if (!Core::UpdaterDisabled()) {
				Core::checkReadyUpdate();
			}
			Core::Restart();
		});
	}

	builder.addSkip();
	if (atTop) {
		builder.addDivider();
	}
}

void BuildExportSection(SectionBuilder &builder) {
	const auto controller = builder.controller();
	const auto session = builder.session();
	const auto showOther = builder.showOther();
	builder.addSkip();
	builder.addDivider();
	builder.addSkip();

	builder.addButton({
		.id = u"advanced/export"_q,
		.title = tr::lng_settings_export_data(),
		.icon = { &st::menuIconExport },
		.onClick = [=] {
			controller->window().hideSettingsAndLayer();
			base::call_delayed(
				st::boxDuration,
				session,
				[=] { Core::App().exportManager().start(session); });
		},
		.keywords = { u"export"_q, u"data"_q, u"backup"_q },
	});

	builder.addButton({
		.id = u"advanced/experimental"_q,
		.title = tr::lng_settings_experimental(),
		.icon = { &st::menuIconExperimental },
		.onClick = [showOther] { showOther(Experimental::Id()); },
		.keywords = { u"experimental"_q, u"beta"_q, u"features"_q },
	});
}

[[nodiscard]] QString AiBridgeTr(
		const QString &zhHans,
		const QString &zhHant,
		const QString &en) {
	const auto id = Lang::GetInstance().id().toLower();
	const auto base = Lang::GetInstance().baseId().toLower();
	const auto combined = id + ' ' + base;
	if (combined.contains(u"hant"_q)
		|| combined.contains(u"tw"_q)
		|| combined.contains(u"hk"_q)) {
		return zhHant;
	} else if (combined.contains(u"hans"_q)
		|| combined.contains(u"cn"_q)
		|| id.startsWith(u"zh"_q)
		|| base.startsWith(u"zh"_q)) {
		return zhHans;
	}
	return en;
}

void BuildAiBridgeSection(SectionBuilder &builder) {
	const auto controller = builder.controller();
	if (!controller) {
		return;
	}

	builder.addDivider();
	builder.addSkip();
	builder.addSubsectionTitle({
		.id = u"advanced/ai_bridge"_q,
		.title = rpl::single(AiBridgeTr(
			u"AI 桥接 (MCP)"_q,
			u"AI 橋接 (MCP)"_q,
			u"AI Bridge (MCP)"_q)),
		.keywords = {
			u"ai"_q,
			u"mcp"_q,
			u"bridge"_q,
			u"markdown"_q,
			u"桥接"_q,
			u"橋接"_q,
		},
	});

	const auto enableToggle = builder.addButton({
		.id = u"advanced/ai_bridge_enable"_q,
		.title = rpl::single(AiBridgeTr(
			u"启用本地 MCP 服务"_q,
			u"啟用本機 MCP 服務"_q,
			u"Enable Local MCP Server"_q)),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(AiBridge::Enabled()),
		.keywords = { u"ai"_q, u"mcp"_q, u"server"_q, u"服务"_q, u"服務"_q },
	});
	if (enableToggle) {
		enableToggle->toggledValue(
		) | rpl::filter([](bool value) {
			return (value != AiBridge::Enabled());
		}) | rpl::on_next([](bool value) {
			AiBridge::SetEnabled(value);
			AiBridge::Reload();
		}, enableToggle->lifetime());
	}

	const auto urlLabel = [] {
		return AiBridge::IsRunning()
			? AiBridge::ActiveMcpUrl()
			: AiBridgeTr(u"已停止"_q, u"已停止"_q, u"Stopped"_q);
	};
	builder.addButton({
		.id = u"advanced/ai_bridge_install_clients"_q,
		.title = rpl::single(AiBridgeTr(
			u"一键接入 AI 客户端（插件 / MCP）"_q,
			u"一鍵接入 AI 客戶端（插件 / MCP）"_q,
			u"One-Click Connect AI Clients (Plugin / MCP)"_q)),
		.st = &st::settingsButtonNoIcon,
		.onClick = [=] {
			controller->show(Box([=](not_null<Ui::GenericBox*> box) {
				box->setTitle(rpl::single(AiBridgeTr(
					u"一键接入 AI 客户端"_q,
					u"一鍵接入 AI 客戶端"_q,
					u"Connect AI Clients"_q)));
				box->addRow(object_ptr<Ui::FlatLabel>(
					box,
					rpl::single(AiBridgeTr(
						u"点击对应客户端即可自动安装插件或写入全局 MCP 配置（自动备份原配置，不覆盖其他服务器）。再次点击可更新或移除："_q,
						u"點擊對應客戶端即可自動安裝插件或寫入全局 MCP 設定（自動備份原設定，不覆蓋其他伺服器）。再次點擊可更新或移除："_q,
						u"Click a client to install the plugin or merge MCP config (backs up existing file automatically):"_q)),
					st::boxLabel));
				const auto clients = AiBridge::DetectAiClients();
				for (const auto &client : clients) {
					const auto statusText = client.installed
						? AiBridgeTr(u"已安装"_q, u"已安裝"_q, u"Installed"_q)
						: client.appDetected
						? AiBridgeTr(u"未安装（已检测到）"_q, u"未安裝（已偵測到）"_q, u"Detected"_q)
						: AiBridgeTr(u"未检测到"_q, u"未偵測到"_q, u"Not detected"_q);
					const auto rowBtn = box->addRow(
						object_ptr<Ui::SettingsButton>(
							box,
							rpl::single(u"%1  ·  %2"_q.arg(client.name, statusText)),
							st::settingsButtonNoIcon));
					rowBtn->setClickedCallback([=, kind = client.kind, name = client.name, wasInstalled = client.installed] {
						if (wasInstalled) {
							controller->show(Box([=](not_null<Ui::GenericBox*> confirm) {
								confirm->setTitle(rpl::single(name));
								confirm->addRow(object_ptr<Ui::FlatLabel>(
									confirm,
									rpl::single(AiBridgeTr(
										u"已检测到该客户端的 Telegram Bridge 配置，请选择更新配置或移除："_q,
										u"已偵測到該客戶端的 Telegram Bridge 設定，請選擇更新設定或移除："_q,
										u"Telegram Bridge is already installed for this client. Update or remove?"_q)),
									st::boxLabel));
								confirm->addButton(rpl::single(AiBridgeTr(
									u"更新配置"_q,
									u"更新設定"_q,
									u"Update"_q)), [=] {
									const auto r = AiBridge::InstallForClient(kind);
									confirm->closeBox();
									box->closeBox();
									controller->showToast(r.ok
										? AiBridgeTr(u"已更新 %1 配置"_q, u"已更新 %1 設定"_q, u"Updated %1"_q).arg(name)
										: r.message);
								});
								confirm->addButton(rpl::single(AiBridgeTr(
									u"移除"_q,
									u"移除"_q,
									u"Remove"_q)), [=] {
									const auto r = AiBridge::UninstallForClient(kind);
									confirm->closeBox();
									box->closeBox();
									controller->showToast(r.ok
										? AiBridgeTr(u"已移除 %1 配置"_q, u"已移除 %1 設定"_q, u"Removed from %1"_q).arg(name)
										: r.message);
								});
								confirm->addLeftButton(tr::lng_cancel(), [=] {
									confirm->closeBox();
								});
							}));
						} else {
							const auto r = AiBridge::InstallForClient(kind);
							box->closeBox();
							controller->showToast(r.ok
								? (kind == AiBridge::AiClientKind::Antigravity
									? AiBridgeTr(
										u"已安装 Antigravity 插件（如未自动启用，请在 Antigravity 插件页打开）"_q,
										u"已安裝 Antigravity 插件（若未自動啟用，請在 Antigravity 插件頁開啟）"_q,
										u"Installed Antigravity plugin (enable in Plugins if needed)"_q)
									: AiBridgeTr(
										u"已一键接入 %1"_q,
										u"已一鍵接入 %1"_q,
										u"Connected %1"_q).arg(name))
								: r.message);
						}
					});
				}
				box->addButton(tr::lng_close(), [=] {
					box->closeBox();
				});
			}));
		},
		.keywords = { u"ai"_q, u"mcp"_q, u"plugin"_q, u"antigravity"_q, u"claude"_q, u"cursor"_q, u"codex"_q, u"插件"_q, u"安装"_q, u"安裝"_q, u"接入"_q },
	});

	const auto personaModeLabel = [] {
		const auto cfg = AiBridge::ReadPersonaConfig();
		if (cfg.mode == u"custom"_q) {
			return AiBridgeTr(u"自定义"_q, u"自訂"_q, u"Custom"_q);
		} else if (cfg.mode == u"default"_q) {
			return AiBridgeTr(u"默认"_q, u"預設"_q, u"Default"_q);
		}
		return AiBridgeTr(u"智能学习"_q, u"智慧學習"_q, u"Smart Learn"_q);
	};
	builder.addButton({
		.id = u"advanced/ai_bridge_reply_persona"_q,
		.title = rpl::single(AiBridgeTr(
			u"AI 回复语气与人设"_q,
			u"AI 回覆語氣與人設"_q,
			u"AI Reply Style & Persona"_q)),
		.st = &st::settingsButtonNoIcon,
		.label = rpl::single(rpl::empty)
			| rpl::then(AiBridge::PersonaChanges())
			| rpl::map(personaModeLabel),
		.onClick = [=] {
			controller->show(Box([=](not_null<Ui::GenericBox*> box) {
				const auto cfg = AiBridge::ReadPersonaConfig();
				const auto selectedMode = std::make_shared<QString>(cfg.mode);
				box->setTitle(rpl::single(AiBridgeTr(
					u"AI 回复语气与人设"_q,
					u"AI 回覆語氣與人設"_q,
					u"AI Reply Style & Persona"_q)));
				box->addRow(object_ptr<Ui::FlatLabel>(
					box,
					rpl::single(AiBridgeTr(
						u"选择 AI 拟草稿或自动回复时的语气策略（与插件 persona.json 实时同步）："_q,
						u"選擇 AI 擬草稿或自動回覆時的語氣策略（與插件 persona.json 即時同步）："_q,
						u"Choose how AI matches your tone when drafting or replying (synced with plugin persona.json):"_q)),
					st::boxLabel));

				const auto group = std::make_shared<Ui::RadiobuttonGroup>(
					cfg.mode == u"default"_q ? 1 : cfg.mode == u"custom"_q ? 2 : 0);
				box->addRow(
					object_ptr<Ui::Radiobutton>(
						box,
						group,
						0,
						AiBridgeTr(
							u"智能学习（推荐）：自动学习号主在该会话的真实语气、长度与习惯"_q,
							u"智慧學習（推薦）：自動學習號主在該會話的真實語氣、長度與習慣"_q,
							u"Smart Learning (Recommended): learn owner's real tone & habits per chat"_q),
						st::defaultBoxCheckbox),
					st::boxRowPadding);
				box->addRow(
					object_ptr<Ui::Radiobutton>(
						box,
						group,
						1,
						AiBridgeTr(
							u"默认模式：标准清晰、自然礼貌的 AI 助手语气"_q,
							u"預設模式：標準清晰、自然禮貌的 AI 助手語氣"_q,
							u"Default: standard clear, polite assistant tone"_q),
						st::defaultBoxCheckbox),
					st::boxRowPadding);
				box->addRow(
					object_ptr<Ui::Radiobutton>(
						box,
						group,
						2,
						AiBridgeTr(
							u"自定义模式：按下方自定义语气 / 人设规则回复"_q,
							u"自訂模式：按下方自訂語氣 / 人設規則回覆"_q,
							u"Custom: follow custom tone / persona prompt below"_q),
						st::defaultBoxCheckbox),
					st::boxRowPadding);

				group->setChangedCallback([=](int value) {
					*selectedMode = (value == 1)
						? u"default"_q
						: (value == 2)
						? u"custom"_q
						: u"smart"_q;
				});

				const auto combineCheck = box->addRow(
					object_ptr<Ui::Checkbox>(
						box,
						AiBridgeTr(
							u"自定义模式同时结合号主上下文智能学习"_q,
							u"自訂模式同時結合號主上下文智慧學習"_q,
							u"Blend custom persona with per-chat smart learning"_q),
						cfg.combineCustomWithSmart,
						st::defaultBoxCheckbox),
					st::boxRowPadding);

				const auto field = box->addRow(
					object_ptr<Ui::InputField>(
						box,
						st::defaultInputField,
						Ui::InputField::Mode::MultiLine,
						rpl::single(AiBridgeTr(
							u"自定义语气 / 人设（例：简短口语、不用句号、直接说重点、不加表情）"_q,
							u"自訂語氣 / 人設（例：簡短口語、不用句號、直接說重點、不加表情）"_q,
							u"Custom persona prompt (e.g. concise, casual, no emoji, direct)"_q)),
						cfg.customPrompt),
					st::boxPadding);

				box->addButton(tr::lng_settings_save(), [=] {
					auto updated = AiBridge::ReadPersonaConfig();
					updated.mode = *selectedMode;
					updated.combineCustomWithSmart = combineCheck->checked();
					updated.customPrompt = field->getLastText().trimmed();
					(void)AiBridge::SavePersonaConfig(updated);
					box->closeBox();
					controller->showToast(AiBridgeTr(
						u"已保存 AI 回复风格"_q,
						u"已儲存 AI 回覆風格"_q,
						u"Saved AI reply persona"_q));
				});
				box->addButton(tr::lng_cancel(), [=] {
					box->closeBox();
				});
			}));
		},
		.keywords = { u"ai"_q, u"persona"_q, u"style"_q, u"tone"_q, u"语气"_q, u"語氣"_q, u"人设"_q, u"人設"_q, u"风格"_q, u"風格"_q },
	});

	const auto listenersLabel = [] {
		const auto total = AiBridge::ActiveWaitCount()
			+ AiBridge::ActiveWatchCount();
		return (total > 0)
			? AiBridgeTr(
				u"%1 个活跃"_q,
				u"%1 個活躍"_q,
				u"%1 active"_q).arg(total)
			: AiBridgeTr(u"无"_q, u"無"_q, u"None"_q);
	};
	builder.addButton({
		.id = u"advanced/ai_bridge_stop_listeners"_q,
		.title = rpl::single(AiBridgeTr(
			u"停止全部 AI 等待与监控"_q,
			u"停止全部 AI 等待與監控"_q,
			u"Stop All AI Waits & Watches"_q)),
		.st = &st::settingsButtonNoIcon,
		.label = rpl::single(rpl::empty)
			| rpl::then(AiBridge::ListenerChanges())
			| rpl::map(listenersLabel),
		.onClick = [=] {
			AiBridge::StopAllListeners();
			controller->showToast(AiBridgeTr(
				u"已停止全部等待与监控"_q,
				u"已停止全部等待與監控"_q,
				u"Stopped all active waits & watches"_q));
		},
		.keywords = { u"ai"_q, u"wait"_q, u"watch"_q, u"stop"_q, u"监控"_q, u"監控"_q, u"停止"_q },
	});

	builder.addButton({
		.id = u"advanced/ai_bridge_copy_url"_q,
		.title = rpl::single(AiBridgeTr(
			u"复制 MCP 地址"_q,
			u"複製 MCP 網址"_q,
			u"Copy MCP URL"_q)),
		.st = &st::settingsButtonNoIcon,
		.label = rpl::single(rpl::empty)
			| rpl::then(AiBridge::StatusChanges())
			| rpl::map(urlLabel),
		.onClick = [=] {
			const auto url = AiBridge::IsRunning()
				? AiBridge::ActiveMcpUrl()
				: u"http://127.0.0.1:%1/mcp"_q.arg(AiBridge::ConfiguredPort());
			QGuiApplication::clipboard()->setText(url);
			controller->showToast(AiBridgeTr(
				u"已复制：%1"_q,
				u"已複製：%1"_q,
				u"Copied: %1"_q).arg(url));
		},
		.keywords = { u"ai"_q, u"mcp"_q, u"url"_q, u"copy"_q, u"复制"_q, u"複製"_q },
	});

	builder.addButton({
		.id = u"advanced/ai_bridge_copy_json"_q,
		.title = rpl::single(AiBridgeTr(
			u"复制 MCP 配置 (HTTP JSON)"_q,
			u"複製 MCP 設定 (HTTP JSON)"_q,
			u"Copy MCP Config (HTTP JSON)"_q)),
		.st = &st::settingsButtonNoIcon,
		.onClick = [=] {
			const auto url = AiBridge::IsRunning()
				? AiBridge::ActiveMcpUrl()
				: u"http://127.0.0.1:%1/mcp"_q.arg(AiBridge::ConfiguredPort());
			QGuiApplication::clipboard()->setText(
				AiBridge::BuildMcpConfigJson(url));
			controller->showToast(AiBridgeTr(
				u"已复制 HTTP MCP 配置"_q,
				u"已複製 HTTP MCP 設定"_q,
				u"Copied HTTP MCP JSON config"_q));
		},
		.keywords = { u"ai"_q, u"mcp"_q, u"json"_q, u"config"_q, u"配置"_q, u"設定"_q },
	});

	builder.addButton({
		.id = u"advanced/ai_bridge_copy_stdio"_q,
		.title = rpl::single(AiBridgeTr(
			u"复制 MCP 配置 (Stdio JSON)"_q,
			u"複製 MCP 設定 (Stdio JSON)"_q,
			u"Copy MCP Config (Stdio JSON)"_q)),
		.st = &st::settingsButtonNoIcon,
		.onClick = [=] {
			QGuiApplication::clipboard()->setText(
				AiBridge::BuildStdioConfigJson());
			controller->showToast(AiBridgeTr(
				u"已复制 Stdio MCP 配置"_q,
				u"已複製 Stdio MCP 設定"_q,
				u"Copied Stdio MCP JSON config"_q));
		},
		.keywords = { u"ai"_q, u"mcp"_q, u"stdio"_q },
	});

	const auto otpToggle = builder.addButton({
		.id = u"advanced/ai_bridge_protect_otp"_q,
		.title = rpl::single(AiBridgeTr(
			u"对 AI 隐藏官方验证码 (777000)"_q,
			u"對 AI 隱藏官方驗證碼 (777000)"_q,
			u"Hide Telegram 777000 (OTP Codes)"_q)),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(AiBridge::ProtectOtpPeer()),
		.keywords = { u"ai"_q, u"otp"_q, u"777000"_q, u"privacy"_q, u"验证码"_q, u"驗證碼"_q },
	});
	if (otpToggle) {
		otpToggle->toggledValue(
		) | rpl::filter([](bool value) {
			return (value != AiBridge::ProtectOtpPeer());
		}) | rpl::on_next([](bool value) {
			AiBridge::SetProtectOtpPeer(value);
		}, otpToggle->lifetime());
	}

	const auto sendSavedToggle = builder.addButton({
		.id = u"advanced/ai_bridge_send_saved"_q,
		.title = rpl::single(AiBridgeTr(
			u"允许 AI 发送到收藏夹"_q,
			u"允許 AI 發送到已儲存訊息"_q,
			u"Allow AI Sending to Saved Messages"_q)),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(AiBridge::AllowSendSavedMessages()),
		.keywords = { u"ai"_q, u"send"_q, u"saved"_q, u"收藏夹"_q, u"已儲存"_q },
	});
	if (sendSavedToggle) {
		sendSavedToggle->toggledValue(
		) | rpl::filter([](bool value) {
			return (value != AiBridge::AllowSendSavedMessages());
		}) | rpl::on_next([](bool value) {
			AiBridge::SetAllowSendSavedMessages(value);
		}, sendSavedToggle->lifetime());
	}

	const auto sendAnyToggle = builder.addButton({
		.id = u"advanced/ai_bridge_send_any"_q,
		.title = rpl::single(AiBridgeTr(
			u"允许 AI 发送到任意聊天"_q,
			u"允許 AI 發送到任意聊天"_q,
			u"Allow AI Sending to Any Chat"_q)),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(AiBridge::AllowSendAnyPeer()),
		.keywords = { u"ai"_q, u"send"_q, u"发送"_q, u"發送"_q },
	});
	if (sendAnyToggle) {
		sendAnyToggle->toggledValue(
		) | rpl::filter([](bool value) {
			return (value != AiBridge::AllowSendAnyPeer());
		}) | rpl::on_next([](bool value) {
			AiBridge::SetAllowSendAnyPeer(value);
		}, sendAnyToggle->lifetime());
	}

	const auto delDeletedToggle = builder.addButton({
		.id = u"advanced/ai_bridge_delete_deleted"_q,
		.title = rpl::single(AiBridgeTr(
			u"允许 AI 删除已注销账号会话"_q,
			u"允許 AI 刪除已註銷帳號會話"_q,
			u"Allow AI Deleting Deleted Accounts"_q)),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(AiBridge::AllowDeleteDeletedAccounts()),
		.keywords = { u"ai"_q, u"delete"_q, u"注销"_q, u"註銷"_q, u"删除"_q, u"刪除"_q },
	});
	if (delDeletedToggle) {
		delDeletedToggle->toggledValue(
		) | rpl::filter([](bool value) {
			return (value != AiBridge::AllowDeleteDeletedAccounts());
		}) | rpl::on_next([](bool value) {
			AiBridge::SetAllowDeleteDeletedAccounts(value);
		}, delDeletedToggle->lifetime());
	}

	const auto delAnyToggle = builder.addButton({
		.id = u"advanced/ai_bridge_delete_any"_q,
		.title = rpl::single(AiBridgeTr(
			u"允许 AI 删除任意会话"_q,
			u"允許 AI 刪除任意會話"_q,
			u"Allow AI Deleting Any Chat"_q)),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(AiBridge::AllowDeleteAnyChat()),
		.keywords = { u"ai"_q, u"delete"_q, u"删除"_q, u"刪除"_q },
	});
	if (delAnyToggle) {
		delAnyToggle->toggledValue(
		) | rpl::filter([](bool value) {
			return (value != AiBridge::AllowDeleteAnyChat());
		}) | rpl::on_next([](bool value) {
			AiBridge::SetAllowDeleteAnyChat(value);
		}, delAnyToggle->lifetime());
	}

	const auto showPeerListEditor = [=](
			const QString &title,
			const QString &hint,
			const QString &current,
			Fn<void(QString)> save) {
		controller->show(Box([=](not_null<Ui::GenericBox*> box) {
			box->setTitle(rpl::single(title));
			box->addRow(object_ptr<Ui::FlatLabel>(
				box,
				rpl::single(hint),
				st::boxLabel));
			const auto field = box->addRow(
				object_ptr<Ui::InputField>(
					box,
					st::defaultInputField,
					Ui::InputField::Mode::MultiLine,
					rpl::single(u"@username, -1001234567890"_q),
					current),
				st::boxPadding);
			box->setFocusCallback([=] {
				field->setFocusFast();
			});
			box->addButton(tr::lng_settings_save(), [=] {
				save(field->getLastText().trimmed());
				box->closeBox();
				controller->showToast(AiBridgeTr(
					u"已保存"_q,
					u"已儲存"_q,
					u"Saved"_q));
			});
			box->addButton(tr::lng_cancel(), [=] {
				box->closeBox();
			});
		}));
	};

	builder.addButton({
		.id = u"advanced/ai_bridge_excluded_peers"_q,
		.title = rpl::single(AiBridgeTr(
			u"编辑隐私排除列表（对 AI 隐藏）"_q,
			u"編輯隱私排除清單（對 AI 隱藏）"_q,
			u"Edit Privacy Excluded Chats"_q)),
		.st = &st::settingsButtonNoIcon,
		.onClick = [=] {
			showPeerListEditor(
				AiBridgeTr(
					u"隐私排除列表"_q,
					u"隱私排除清單"_q,
					u"Privacy Excluded Chats"_q),
				AiBridgeTr(
					u"用逗号分隔 @用户名 或聊天 ID，列表中的会话不会对 AI 可见："_q,
					u"用逗號分隔 @用戶名 或聊天 ID，清單中的會話不會對 AI 可見："_q,
					u"Comma-separated @usernames or chat IDs hidden from AI:"_q),
				AiBridge::ExcludedPeersRaw(),
				[](QString v) { AiBridge::SetExcludedPeersRaw(v); });
		},
		.keywords = { u"ai"_q, u"exclude"_q, u"blacklist"_q, u"隐私"_q, u"隱私"_q, u"黑名单"_q, u"黑名單"_q },
	});

	builder.addButton({
		.id = u"advanced/ai_bridge_send_whitelist"_q,
		.title = rpl::single(AiBridgeTr(
			u"编辑发送白名单"_q,
			u"編輯發送白名單"_q,
			u"Edit Send Whitelist"_q)),
		.st = &st::settingsButtonNoIcon,
		.onClick = [=] {
			showPeerListEditor(
				AiBridgeTr(
					u"AI 发送白名单"_q,
					u"AI 發送白名單"_q,
					u"AI Send Whitelist"_q),
				AiBridgeTr(
					u"用逗号分隔 @用户名 或聊天 ID，允许 AI 直接向这些会话发消息："_q,
					u"用逗號分隔 @用戶名 或聊天 ID，允許 AI 直接向這些會話發訊息："_q,
					u"Comma-separated @usernames or chat IDs allowed for AI sending:"_q),
				AiBridge::SendWhitelistRaw(),
				[](QString v) { AiBridge::SetSendWhitelistRaw(v); });
		},
		.keywords = { u"ai"_q, u"whitelist"_q, u"send"_q, u"白名单"_q, u"白名單"_q },
	});

	const auto mdToggle = builder.addButton({
		.id = u"advanced/ai_bridge_auto_markdown"_q,
		.title = rpl::single(AiBridgeTr(
			u"粘贴 Markdown 时自动转换格式"_q,
			u"貼上 Markdown 時自動轉換格式"_q,
			u"Auto-Format Pasted Markdown"_q)),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(AiBridge::AutoMarkdownPasteEnabled()),
		.keywords = { u"ai"_q, u"markdown"_q, u"paste"_q, u"粘贴"_q, u"貼上"_q },
	});
	if (mdToggle) {
		mdToggle->toggledValue(
		) | rpl::filter([](bool value) {
			return (value != AiBridge::AutoMarkdownPasteEnabled());
		}) | rpl::on_next([](bool value) {
			AiBridge::SetAutoMarkdownPasteEnabled(value);
		}, mdToggle->lifetime());
	}

	const auto localSearchToggle = builder.addButton({
		.id = u"advanced/ai_bridge_local_search_index"_q,
		.title = rpl::single(AiBridgeTr(
			u"启用本地中文全文搜索索引 (FTS5)"_q,
			u"啟用本機中文全文搜尋索引 (FTS5)"_q,
			u"Enable Local Chinese Full-Text Search Index (FTS5)"_q)),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(AiBridge::LocalSearchIndexEnabled()),
		.keywords = {
			u"search"_q, u"chinese"_q, u"cjk"_q, u"fts"_q, u"pinyin"_q,
			u"搜索"_q, u"搜尋"_q, u"中文"_q, u"索引"_q, u"拼音"_q,
		},
	});
	if (localSearchToggle) {
		localSearchToggle->toggledValue(
		) | rpl::filter([](bool value) {
			return (value != AiBridge::LocalSearchIndexEnabled());
		}) | rpl::on_next([](bool value) {
			AiBridge::SetLocalSearchIndexEnabled(value);
		}, localSearchToggle->lifetime());
	}

	const auto activeUserId = controller->session().userId().bare;
	const auto searchIndexLabel = [=] {
		const auto st = AiBridge::SearchIndex::Stats(activeUserId);
		if (st.syncRunning) {
			return AiBridgeTr(
				u"同步中 %1/%2"_q,
				u"同步中 %1/%2"_q,
				u"Syncing %1/%2"_q).arg(st.syncChatsDone).arg(st.syncChatsTotal);
		}
		const auto mb = double(st.dbSizeBytes) / (1024.0 * 1024.0);
		return AiBridgeTr(
			u"%1 条 · %2 MB"_q,
			u"%1 條 · %2 MB"_q,
			u"%1 msgs · %2 MB"_q)
			.arg(st.messageCount)
			.arg(QString::number(mb, 'f', 1));
	};
	builder.addButton({
		.id = u"advanced/ai_bridge_local_search_manage"_q,
		.title = rpl::single(AiBridgeTr(
			u"管理本地中文搜索索引"_q,
			u"管理本機中文搜尋索引"_q,
			u"Manage Local Chinese Search Index"_q)),
		.st = &st::settingsButtonNoIcon,
		.label = rpl::single(rpl::empty)
			| rpl::then(AiBridge::SearchIndex::StatusChanges())
			| rpl::map(searchIndexLabel),
		.onClick = [=] {
			controller->show(Box([=](not_null<Ui::GenericBox*> box) {
				box->setTitle(rpl::single(AiBridgeTr(
					u"本地中文搜索索引 (SQLite FTS5)"_q,
					u"本機中文搜尋索引 (SQLite FTS5)"_q,
					u"Local Chinese Search Index (SQLite FTS5)"_q)));
				const auto formatInfo = [=] {
					const auto st = AiBridge::SearchIndex::Stats(activeUserId);
					const auto mb = double(st.dbSizeBytes) / (1024.0 * 1024.0);
					auto text = AiBridgeTr(
						u"已索引消息：%1 条（覆盖 %2 个会话）\n索引体积：%3 MB\n\n"
						u"说明：已自动开启联系人/群组/话题的中文任意子串、简繁互通与拼音搜索；"
						u"聊天消息会在日常浏览和收发时自动后台写入本地 FTS5 索引，并在群内/全局搜索及 AI MCP 中自动融合。\n\n"
						u"如需立即搜索历史老消息，可点击下方按钮在后台低频同步最近 80 个会话（每会话最多 2000 条，不占额外内存）。"_q,
						u"已索引訊息：%1 條（涵蓋 %2 個會話）\n索引大小：%3 MB\n\n"
						u"說明：已自動開啟聯絡人/群組/話題的中文任意子字串、簡繁互通與拼音搜尋；"
						u"聊天訊息會在日常瀏覽與收發時自動背景寫入本機 FTS5 索引，並在群內/全域搜尋及 AI MCP 中自動融合。\n\n"
						u"如需立即搜尋歷史舊訊息，可點擊下方按鈕在背景低頻同步最近 80 個會話（每會話最多 2000 條，不佔額外記憶體）。"_q,
						u"Indexed messages: %1 across %2 chats\nDatabase size: %3 MB\n\n"
						u"Contacts/chats/topics support CJK substring, Trad/Simp, and Pinyin search. "
						u"Chat messages are passively indexed into local SQLite FTS5 and merged into native & MCP search.\n\n"
						u"Click below to politely sync up to 80 recent chats (2000 msgs/chat) in the background."_q)
						.arg(st.messageCount)
						.arg(st.chatCount)
						.arg(QString::number(mb, 'f', 2));
					if (st.syncRunning) {
						text += AiBridgeTr(
							u"\n\n当前同步进度：%1/%2（%3，已新增 %4 条）"_q,
							u"\n\n目前同步進度：%1/%2（%3，已新增 %4 條）"_q,
							u"\n\nSync progress: %1/%2 (%3, +%4 msgs)"_q)
							.arg(st.syncChatsDone)
							.arg(st.syncChatsTotal)
							.arg(st.syncStatusText)
							.arg(st.syncMessagesAdded);
					}
					return text;
				};
				const auto infoLabel = box->addRow(object_ptr<Ui::FlatLabel>(
					box,
					rpl::single(formatInfo()),
					st::boxLabel));
				AiBridge::SearchIndex::StatusChanges(
				) | rpl::on_next([=] {
					infoLabel->setText(formatInfo());
				}, infoLabel->lifetime());

				const auto isRunning = AiBridge::SearchIndex::IsHistorySyncRunning(activeUserId);
				box->addButton(rpl::single(isRunning
					? AiBridgeTr(u"停止同步"_q, u"停止同步"_q, u"Stop Sync"_q)
					: AiBridgeTr(u"同步最近会话历史"_q, u"同步最近會話歷史"_q, u"Sync Recent Chats"_q)), [=] {
					if (AiBridge::SearchIndex::IsHistorySyncRunning(activeUserId)) {
						AiBridge::SearchIndex::StopHistorySync(activeUserId);
						controller->showToast(AiBridgeTr(
							u"已停止后台索引同步"_q,
							u"已停止背景索引同步"_q,
							u"Stopped background index sync"_q));
					} else {
						AiBridge::SearchIndex::StartHistorySync(&controller->session(), nullptr, 80, 2000);
						controller->showToast(AiBridgeTr(
							u"已开始后台同步最近 80 个会话历史"_q,
							u"已開始背景同步最近 80 個會話歷史"_q,
							u"Started background sync for 80 recent chats"_q));
					}
					box->closeBox();
				});
				box->addLeftButton(rpl::single(AiBridgeTr(
					u"清空索引"_q,
					u"清空索引"_q,
					u"Clear Index"_q)), [=] {
					AiBridge::SearchIndex::ClearAccount(activeUserId, [=] {
						controller->showToast(AiBridgeTr(
							u"已清空当前账号的本地搜索索引"_q,
							u"已清空目前帳號的本機搜尋索引"_q,
							u"Cleared local search index for this account"_q));
					});
					box->closeBox();
				});
				box->addButton(tr::lng_close(), [=] {
					box->closeBox();
				});
			}));
		},
		.keywords = {
			u"search"_q, u"chinese"_q, u"index"_q, u"fts"_q, u"sync"_q,
			u"搜索"_q, u"搜尋"_q, u"中文"_q, u"索引"_q, u"同步"_q,
		},
	});

	builder.addSkip();
}

void BuildScreenReaderSection(SectionBuilder &builder) {
	const auto detected = base::ScreenReaderState::Instance()->active();
	const auto disabled = Ui::ScreenReaderModeDisabled();
	if (!detected || !disabled) {
		return;
	}

	builder.addDivider();
	builder.addSkip();
	builder.addSubsectionTitle({
		.id = u"advanced/screen_reader"_q,
		.title = tr::lng_screen_reader_settings_title(),
		.keywords = { u"screen reader"_q, u"accessibility"_q, u"voiceover"_q },
	});

	const auto toggle = builder.addButton({
		.id = u"advanced/screen_reader_disable"_q,
		.title = tr::lng_screen_reader_settings_disable(),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(disabled),
		.keywords = { u"screen reader"_q, u"accessibility"_q },
	});

	if (toggle) {
		toggle->toggledValue(
		) | rpl::filter([=](bool value) {
			return (value != Ui::ScreenReaderModeDisabled());
		}) | rpl::on_next([=](bool value) {
			Core::App().settings().writePref<bool>(
				Core::kScreenReaderModeDisabledKey,
				value);
			Core::App().saveSettingsDelayed();
			Ui::SetScreenReaderModeDisabled(value);
		}, toggle->lifetime());
	}

	builder.addSkip();
}

class Advanced : public Section<Advanced> {
public:
	Advanced(
		QWidget *parent,
		not_null<Window::SessionController*> controller);

	[[nodiscard]] rpl::producer<QString> title() override;

private:
	void setupContent();

};

const auto kMeta = BuildHelper({
	.id = Advanced::Id(),
	.parentId = MainId(),
	.title = &tr::lng_settings_advanced,
	.icon = &st::menuIconManage,
}, [](SectionBuilder &builder) {
	const auto autoUpdate = cAutoUpdate();

	if (!autoUpdate) {
		BuildUpdateSection(builder, true);
	}
	BuildDataStorageSection(builder);
	BuildAutoDownloadSection(builder);
	BuildWindowTitleSection(builder);
#if !defined Q_OS_WIN && !defined Q_OS_MACOS
	BuildWindowCloseBehaviorSection(builder);
#endif
	BuildSystemIntegrationSection(builder);
	BuildPerformanceSection(builder);
	BuildSpellcheckerSection(builder);
	BuildAiBridgeSection(builder);
	BuildScreenReaderSection(builder);
	if (autoUpdate) {
		BuildUpdateSection(builder, false);
	}
	BuildExportSection(builder);
});

const SectionBuildMethod kAdvancedSection = kMeta.build;

Advanced::Advanced(
	QWidget *parent,
	not_null<Window::SessionController*> controller)
: Section(parent, controller) {
	setupContent();
}

rpl::producer<QString> Advanced::title() {
	return tr::lng_settings_advanced();
}

void Advanced::setupContent() {
	const auto content = Ui::CreateChild<Ui::VerticalLayout>(this);

	build(content, kAdvancedSection);

	Ui::ResizeFitChild(this, content);
}

} // namespace

void SetupConnectionType(
		not_null<Window::Controller*> controller,
		not_null<::Main::Account*> account,
		not_null<Ui::VerticalLayout*> container) {
	const auto connectionType = [=] {
		const auto transport = account->mtp().dctransport();
		if (!Core::App().settings().proxy().isEnabled()) {
			return transport.isEmpty()
				? tr::lng_connection_auto_connecting(tr::now)
				: tr::lng_connection_auto(tr::now, lt_transport, transport);
		} else {
			return transport.isEmpty()
				? tr::lng_connection_proxy_connecting(tr::now)
				: tr::lng_connection_proxy(tr::now, lt_transport, transport);
		}
	};
	const auto button = AddButtonWithLabel(
		container,
		tr::lng_settings_connection_type(),
		rpl::merge(
			Core::App().settings().proxy().connectionTypeChanges(),
			tr::lng_connection_auto_connecting() | rpl::to_empty
		) | rpl::map([=] { return connectionType(); }),
		st::settingsButton,
		{ &st::menuIconNetwork });
	button->addClickHandler([=] {
		controller->show(ProxiesBoxController::CreateOwningBox(account));
	});
}

bool HasUpdate() {
	return !Core::UpdaterDisabled();
}

void SetupUpdate(not_null<Ui::VerticalLayout*> container) {
	if (!HasUpdate()) {
		return;
	}

	const auto texts = Ui::CreateChild<rpl::event_stream<QString>>(
		container.get());
	const auto downloading = Ui::CreateChild<rpl::event_stream<bool>>(
		container.get());
	const auto version = tr::lng_settings_current_version(
		tr::now,
		lt_version,
		currentVersionText());
	const auto toggle = container->add(object_ptr<Button>(
		container,
		tr::lng_settings_update_automatically(),
		st::settingsUpdateToggle));
	const auto label = Ui::CreateChild<Ui::FlatLabel>(
		toggle,
		texts->events(),
		st::settingsUpdateState);

	const auto options = container->add(
		object_ptr<Ui::SlideWrap<Ui::VerticalLayout>>(
			container,
			object_ptr<Ui::VerticalLayout>(container)));
	const auto inner = options->entity();
	const auto install = (cAlphaVersion()
		|| Core::BuildIsCanary
		|| KSandbox::isInside())
		? nullptr
		: inner->add(object_ptr<Button>(
			inner,
			tr::lng_settings_install_beta(),
			st::settingsButtonNoIcon));

	const auto check = inner->add(object_ptr<Button>(
		inner,
		tr::lng_settings_check_now(),
		st::settingsButtonNoIcon));
	const auto update = Ui::CreateChild<Button>(
		check,
		tr::lng_update_telegram(),
		st::settingsUpdate);
	update->hide();
	check->widthValue() | rpl::on_next([=](int width) {
		update->resizeToWidth(width);
		update->moveToLeft(0, 0);
	}, update->lifetime());

	rpl::combine(
		toggle->widthValue(),
		label->widthValue()
	) | rpl::on_next([=] {
		label->moveToLeft(
			st::settingsUpdateStatePosition.x(),
			st::settingsUpdateStatePosition.y());
	}, label->lifetime());
	label->setAttribute(Qt::WA_TransparentForMouseEvents);

	toggle->toggleOn(rpl::single(cAutoUpdate()));
	toggle->toggledValue(
	) | rpl::filter([](bool toggled) {
		return (toggled != cAutoUpdate());
	}) | rpl::on_next([=](bool toggled) {
		cSetAutoUpdate(toggled);

		Local::writeSettings();
		Core::UpdateChecker checker;
		if (cAutoUpdate()) {
			checker.start();
		} else {
			checker.stop();
			SetDefaultStatus(checker, texts, downloading, update, version);
		}
	}, toggle->lifetime());

	if (install) {
		install->toggleOn(rpl::single(cInstallBetaVersion()));
		install->toggledValue(
		) | rpl::filter([](bool toggled) {
			return (toggled != cInstallBetaVersion());
		}) | rpl::on_next([=](bool toggled) {
			cSetInstallBetaVersion(toggled);
			Core::Launcher::Instance().writeInstallBetaVersionsSetting();

			Core::UpdateChecker checker;
			checker.stop();
			if (toggled) {
				cSetLastUpdateCheck(0);
			}
			checker.start();
		}, toggle->lifetime());
	}

	Core::UpdateChecker checker;
	options->toggleOn(rpl::combine(
		toggle->toggledValue(),
		downloading->events_starting_with(
			checker.state() == Core::UpdateChecker::State::Download)
	) | rpl::map([](bool check, bool downloading) {
		return check && !downloading;
	}));

	SubscribeToUpdateChecker(checker, options, texts, downloading, update);
	SetDefaultStatus(checker, texts, downloading, update, version);

	check->addClickHandler([] {
		Core::UpdateChecker checker;

		cSetLastUpdateCheck(0);
		checker.start();
	});
	update->addClickHandler([] {
		if (!Core::UpdaterDisabled()) {
			Core::checkReadyUpdate();
		}
		Core::Restart();
	});
}

void SetupWindowTitleContent(
		Window::SessionController *controller,
		not_null<Ui::VerticalLayout*> container) {
	const auto checkbox = [&](rpl::producer<QString> &&label, bool checked) {
		return object_ptr<Ui::Checkbox>(
			container,
			std::move(label),
			checked,
			st::settingsCheckbox);
	};
	const auto addCheckbox = [&](
			rpl::producer<QString> &&label,
			bool checked) {
		return container->add(
			checkbox(std::move(label), checked),
			st::settingsCheckboxPadding);
	};
	const auto settings = &Core::App().settings();
	if (controller) {
		const auto content = [=] {
			return settings->windowTitleContent();
		};
		const auto showChatName = addCheckbox(
			tr::lng_settings_title_chat_name(),
			!content().hideChatName);
		BindTitleChatNameCheckbox(showChatName);

#ifdef Q_OS_MACOS
		const auto showChatIcon = addCheckbox(
			tr::lng_settings_title_chat_icon(),
			Platform::WindowTitleChatIconShown());
		BindTitleChatIconCheckbox(showChatIcon);
#endif // Q_OS_MACOS

		if (Core::App().domain().accountsAuthedCount() > 1) {
			const auto showAccountName = addCheckbox(
				tr::lng_settings_title_account_name(),
				!content().hideAccountName);
			showAccountName->checkedChanges(
			) | rpl::filter([=](bool checked) {
				return (checked == content().hideAccountName);
			}) | rpl::on_next([=](bool checked) {
				auto updated = content();
				updated.hideAccountName = !checked;
				settings->setWindowTitleContent(updated);
				Core::App().saveSettingsDelayed();
			}, showAccountName->lifetime());
		}

		const auto showTotalUnread = addCheckbox(
			tr::lng_settings_title_total_count(),
			!content().hideTotalUnread);
		showTotalUnread->checkedChanges(
		) | rpl::filter([=](bool checked) {
			return (checked == content().hideTotalUnread);
		}) | rpl::on_next([=](bool checked) {
			auto updated = content();
			updated.hideTotalUnread = !checked;
			settings->setWindowTitleContent(updated);
			Core::App().saveSettingsDelayed();
		}, showTotalUnread->lifetime());
	}

	if (Ui::Platform::NativeWindowFrameSupported()) {
		const auto nativeFrame = addCheckbox(
			Platform::IsWayland()
				? tr::lng_settings_qt_frame()
				: tr::lng_settings_native_frame(),
			Core::App().settings().nativeWindowFrame());

		nativeFrame->checkedChanges(
		) | rpl::filter([](bool checked) {
			return (checked != Core::App().settings().nativeWindowFrame());
		}) | rpl::on_next([=](bool checked) {
			Core::App().settings().setNativeWindowFrame(checked);
			Core::App().saveSettingsDelayed();
		}, nativeFrame->lifetime());
	}
}

void SetupSystemIntegrationContent(
		Window::SessionController *controller,
		not_null<Ui::VerticalLayout*> container) {
	using WorkMode = Core::Settings::WorkMode;

	const auto checkbox = [&](rpl::producer<QString> &&label, bool checked) {
		return object_ptr<Ui::Checkbox>(
			container,
			std::move(label),
			checked,
			st::settingsCheckbox);
	};
	const auto addCheckbox = [&](
			rpl::producer<QString> &&label,
			bool checked) {
		return container->add(
			checkbox(std::move(label), checked),
			st::settingsCheckboxPadding);
	};
	const auto addSlidingCheckbox = [&](
			rpl::producer<QString> &&label,
			bool checked) {
		return container->add(
			object_ptr<Ui::SlideWrap<Ui::Checkbox>>(
				container,
				checkbox(std::move(label), checked),
				st::settingsCheckboxPadding));
	};

	const auto settings = &Core::App().settings();
	if (Platform::TrayIconSupported()) {
		const auto trayEnabled = [=] {
			const auto workMode = settings->workMode();
			return (workMode == WorkMode::TrayOnly)
				|| (workMode == WorkMode::WindowAndTray);
		};
		const auto tray = addCheckbox(
			tr::lng_settings_workmode_tray(),
			trayEnabled());
		const auto monochrome = Platform::HasMonochromeSetting()
			? addSlidingCheckbox(
				tr::lng_settings_monochrome_icon(),
				settings->trayIconMonochrome())
			: nullptr;
		if (monochrome) {
			monochrome->toggle(tray->checked(), anim::type::instant);

			monochrome->entity()->checkedChanges(
			) | rpl::filter([=](bool value) {
				return (value != settings->trayIconMonochrome());
			}) | rpl::on_next([=](bool value) {
				settings->setTrayIconMonochrome(value);
				Core::App().saveSettingsDelayed();
			}, monochrome->lifetime());
		}

		const auto taskbarEnabled = [=] {
			const auto workMode = settings->workMode();
			return (workMode == WorkMode::WindowOnly)
				|| (workMode == WorkMode::WindowAndTray);
		};
		const auto taskbar = Platform::SkipTaskbarSupported()
			? addCheckbox(
				tr::lng_settings_workmode_window(),
				taskbarEnabled())
			: nullptr;

		const auto updateWorkmode = [=] {
			const auto newMode = tray->checked()
				? ((!taskbar || taskbar->checked())
					? WorkMode::WindowAndTray
					: WorkMode::TrayOnly)
				: WorkMode::WindowOnly;
			if ((newMode == WorkMode::WindowAndTray
				|| newMode == WorkMode::TrayOnly)
				&& settings->workMode() != newMode) {
				cSetSeenTrayTooltip(false);
			}
			settings->setWorkMode(newMode);
			Core::App().saveSettingsDelayed();
		};

		tray->checkedChanges(
		) | rpl::filter([=](bool checked) {
			return (checked != trayEnabled());
		}) | rpl::on_next([=](bool checked) {
			if (!checked && taskbar && !taskbar->checked()) {
				taskbar->setChecked(true);
			} else {
				updateWorkmode();
			}
			if (monochrome) {
				monochrome->toggle(checked, anim::type::normal);
			}
		}, tray->lifetime());

		if (taskbar) {
			taskbar->checkedChanges(
			) | rpl::filter([=](bool checked) {
				return (checked != taskbarEnabled());
			}) | rpl::on_next([=](bool checked) {
				if (!checked && !tray->checked()) {
					tray->setChecked(true);
				} else {
					updateWorkmode();
				}
			}, taskbar->lifetime());
		}
	}

#ifdef Q_OS_MACOS
	const auto warnBeforeQuit = addCheckbox(
		tr::lng_settings_mac_warn_before_quit(
			lt_text,
			rpl::single(Platform::ConfirmQuit::QuitKeysString())),
		settings->macWarnBeforeQuit());
	warnBeforeQuit->checkedChanges(
	) | rpl::filter([=](bool checked) {
		return (checked != settings->macWarnBeforeQuit());
	}) | rpl::on_next([=](bool checked) {
		settings->setMacWarnBeforeQuit(checked);
		Core::App().saveSettingsDelayed();
	}, warnBeforeQuit->lifetime());

#ifndef OS_MAC_STORE
	const auto enabled = [=] {
		const auto digest = base::Platform::CurrentCustomAppIconDigest();
		return digest && (settings->macRoundIconDigest() == digest);
	};
	const auto roundIcon = addCheckbox(
		tr::lng_settings_mac_round_icon(),
		enabled());
	roundIcon->checkedChanges(
	) | rpl::filter([=](bool checked) {
		return (checked != enabled());
	}) | rpl::on_next([=](bool checked) {
		const auto digest = checked
			? base::Platform::SetCustomAppIcon(IconMacRound())
			: std::optional<uint64>();
		if (!checked) {
			base::Platform::ClearCustomAppIcon();
		}
		Window::OverrideApplicationIcon(checked ? IconMacRound() : QImage());
		Core::App().refreshApplicationIcon();
		settings->setMacRoundIconDigest(digest);
		Core::App().saveSettings();
	}, roundIcon->lifetime());
#endif // OS_MAC_STORE
#elif defined Q_OS_WIN // Q_OS_MACOS
	using Behavior = Core::Settings::CloseBehavior;
	const auto closeToTaskbar = addSlidingCheckbox(
		tr::lng_settings_close_to_taskbar(),
		settings->closeBehavior() == Behavior::CloseToTaskbar);

	const auto closeToTaskbarShown = std::make_shared<
		rpl::variable<bool>
	>(false);
	settings->workModeValue(
	) | rpl::on_next([=](WorkMode workMode) {
		*closeToTaskbarShown = !Core::App().tray().has();
	}, closeToTaskbar->lifetime());

	closeToTaskbar->toggleOn(closeToTaskbarShown->value());
	closeToTaskbar->entity()->checkedChanges(
	) | rpl::map([=](bool checked) {
		return checked ? Behavior::CloseToTaskbar : Behavior::Quit;
	}) | rpl::filter([=](Behavior value) {
		return (settings->closeBehavior() != value);
	}) | rpl::on_next([=](Behavior value) {
		settings->setCloseBehavior(value);
		Local::writeSettings();
	}, closeToTaskbar->lifetime());
#endif // Q_OS_MACOS || Q_OS_WIN

	if (Platform::AutostartSupported() && controller) {
		const auto minimizedToggled = [=] {
			// This path also avoids hiding a verified launch prompt.
			return cStartMinimized()
				&& !controller->session().domain().local().hasLocalPasscode();
		};

		const auto autostart = addCheckbox(
			tr::lng_settings_auto_start(),
			cAutoStart());
		const auto minimized = addSlidingCheckbox(
			tr::lng_settings_start_min(),
			minimizedToggled());

		autostart->checkedChanges(
		) | rpl::filter([](bool checked) {
			return (checked != cAutoStart());
		}) | rpl::on_next([=](bool checked) {
			const auto weak = base::make_weak(controller);
			cSetAutoStart(checked);
			Platform::AutostartToggle(checked, crl::guard(autostart, [=](
					bool enabled) {
				if (checked && !enabled && weak) {
					weak->window().showToast(
						Lang::Hard::AutostartEnableError());
				}
				Ui::PostponeCall(autostart, [=] {
					autostart->setChecked(enabled);
				});
				if (enabled || !minimized->entity()->checked()) {
					Local::writeSettings();
				} else {
					minimized->entity()->setChecked(false);
				}
			}));
		}, autostart->lifetime());

		Platform::AutostartRequestStateFromSystem(crl::guard(
			controller,
			[=](bool enabled) { autostart->setChecked(enabled); }));

		minimized->toggleOn(autostart->checkedValue());
		minimized->entity()->checkedChanges(
		) | rpl::filter([=](bool checked) {
			return (checked != minimizedToggled());
		}) | rpl::on_next([=](bool checked) {
			// Keep the verified prompt refusal in this path too.
			if (controller->session().domain().local().hasLocalPasscode()) {
				minimized->entity()->setChecked(false);
				controller->show(Ui::MakeInformBox(
					tr::lng_error_start_minimized_passcoded()));
			} else {
				cSetStartMinimized(checked);
				Local::writeSettings();
			}
		}, minimized->lifetime());

		controller->session().domain().local().localPasscodeChanged(
		) | rpl::on_next([=] {
			minimized->entity()->setChecked(minimizedToggled());
		}, minimized->lifetime());
	}

	if (Platform::IsWindows() && !Platform::IsWindowsStoreBuild()) {
		const auto sendto = addCheckbox(
			tr::lng_settings_add_sendto(),
			cSendToMenu());

		sendto->checkedChanges(
		) | rpl::filter([](bool checked) {
			return (checked != cSendToMenu());
		}) | rpl::on_next([](bool checked) {
			cSetSendToMenu(checked);
			psSendToMenu(checked);
			Local::writeSettings();
		}, sendto->lifetime());
	}
}

void SetupAnimations(
		not_null<Window::Controller*> window,
		not_null<Ui::VerticalLayout*> container) {
	container->add(object_ptr<Button>(
		container,
		tr::lng_settings_power_menu(),
		st::settingsButtonNoIcon
	))->setClickedCallback([=] {
		window->show(Box(PowerSavingBox, PowerSaving::Flags()));
	});
}

void ArchiveSettingsBox(
		not_null<Ui::GenericBox*> box,
		not_null<Window::SessionController*> controller) {
	box->setTitle(tr::lng_settings_archive_title());
	box->setWidth(st::boxWideWidth);

	box->addButton(tr::lng_about_done(), [=] { box->closeBox(); });

	PreloadArchiveSettings(&controller->session());

	struct State {
		Ui::SlideWrap<Ui::VerticalLayout> *foldersWrap = nullptr;
		Ui::SettingsButton *folders = nullptr;
	};
	const auto state = box->lifetime().make_state<State>();
	const auto privacy = &controller->session().api().globalPrivacy();

	const auto container = box->verticalLayout();
	AddSkip(container);
	AddSubsectionTitle(container, tr::lng_settings_unmuted_chats());

	using Unarchive = Api::UnarchiveOnNewMessage;
	container->add(object_ptr<Button>(
		container,
		tr::lng_settings_always_in_archive(),
		st::settingsButtonNoIcon
	))->toggleOn(privacy->unarchiveOnNewMessage(
	) | rpl::map(
		rpl::mappers::_1 == Unarchive::None
	))->toggledChanges(
	) | rpl::filter([=](bool toggled) {
		const auto current = privacy->unarchiveOnNewMessageCurrent();
		state->foldersWrap->toggle(!toggled, anim::type::normal);
		return toggled != (current == Unarchive::None);
	}) | rpl::on_next([=](bool toggled) {
		privacy->updateUnarchiveOnNewMessage(toggled
			? Unarchive::None
			: state->folders->toggled()
			? Unarchive::NotInFoldersUnmuted
			: Unarchive::AnyUnmuted);
	}, container->lifetime());

	AddSkip(container);
	AddDividerText(container, tr::lng_settings_unmuted_chats_about());

	state->foldersWrap = container->add(
		object_ptr<Ui::SlideWrap<Ui::VerticalLayout>>(
			container,
			object_ptr<Ui::VerticalLayout>(container)));
	const auto inner = state->foldersWrap->entity();
	AddSkip(inner);
	AddSubsectionTitle(inner, tr::lng_settings_chats_from_folders());

	state->folders = inner->add(object_ptr<Button>(
		inner,
		tr::lng_settings_always_in_archive(),
		st::settingsButtonNoIcon
	))->toggleOn(privacy->unarchiveOnNewMessage(
	) | rpl::map(
		rpl::mappers::_1 != Unarchive::AnyUnmuted
	));
	state->folders->toggledChanges(
	) | rpl::filter([=](bool toggled) {
		const auto current = privacy->unarchiveOnNewMessageCurrent();
		return toggled != (current != Unarchive::AnyUnmuted);
	}) | rpl::on_next([=](bool toggled) {
		const auto current = privacy->unarchiveOnNewMessageCurrent();
		privacy->updateUnarchiveOnNewMessage(!toggled
			? Unarchive::AnyUnmuted
			: (current == Unarchive::AnyUnmuted)
			? Unarchive::NotInFoldersUnmuted
			: current);
	}, inner->lifetime());

	AddSkip(inner);
	AddDividerText(inner, tr::lng_settings_chats_from_folders_about());

	state->foldersWrap->toggle(
		privacy->unarchiveOnNewMessageCurrent() != Unarchive::None,
		anim::type::instant);

	SetupArchiveAndMute(controller, box->verticalLayout());
}

void PreloadArchiveSettings(not_null<::Main::Session*> session) {
	session->api().globalPrivacy().reload();
}

Type AdvancedId() {
	return Advanced::Id();
}

} // namespace Settings
