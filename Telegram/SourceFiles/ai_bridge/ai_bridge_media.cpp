/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "ai_bridge/ai_bridge_media.h"

#include "base/timer.h"
#include "core/mime_type.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_file_origin.h"
#include "data/data_media_types.h"
#include "data/data_photo.h"
#include "data/data_photo_media.h"
#include "data/data_session.h"
#include "history/history_item.h"
#include "main/main_session.h"
#include "media/view/media_view_recognition_selection.h"
#include "platform/platform_text_recognition.h"
#include "storage/cache/storage_cache_database.h"
#include "ui/image/image.h"

#include <QtCore/QBuffer>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>

namespace AiBridge {
namespace {

constexpr auto kDownloadTimeout = crl::time(25000);
constexpr auto kMaxCacheBytes = qint64(500LL * 1024 * 1024);
constexpr auto kMaxCacheAgeSeconds = qint64(24 * 3600);
constexpr auto kInlineImageMaxSide = 1600;

[[nodiscard]] bool IsJpegBytes(const QByteArray &bytes) {
	return (bytes.size() >= 2)
		&& (uchar(bytes[0]) == 0xFF)
		&& (uchar(bytes[1]) == 0xD8);
}

[[nodiscard]] bool IsPngBytes(const QByteArray &bytes) {
	return (bytes.size() >= 8)
		&& (uchar(bytes[0]) == 0x89)
		&& (bytes[1] == 'P')
		&& (bytes[2] == 'N')
		&& (bytes[3] == 'G');
}

[[nodiscard]] QString WriteBytesToFile(
		const QString &path,
		const QByteArray &bytes) {
	if (bytes.isEmpty()) {
		return QString();
	}
	const auto info = QFileInfo(path);
	if (info.exists() && info.size() == bytes.size()) {
		return info.absoluteFilePath();
	}
	auto file = QFile(path);
	if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)
		|| file.write(bytes) != bytes.size()
		|| !file.flush()) {
		return QString();
	}
	file.close();
	return info.absoluteFilePath();
}

[[nodiscard]] QString WriteImageToFile(
		const QString &path,
		const QImage &image) {
	if (image.isNull()) {
		return QString();
	}
	const auto info = QFileInfo(path);
	if (info.exists() && info.size() > 0) {
		return info.absoluteFilePath();
	}
	if (!image.save(path, "JPG", 92)) {
		return QString();
	}
	return info.absoluteFilePath();
}

[[nodiscard]] QString DocumentExtension(not_null<DocumentData*> document) {
	const auto name = document->filename();
	if (const auto dot = name.lastIndexOf('.'); dot >= 0) {
		const auto ext = name.mid(dot);
		if (ext.size() > 1
			&& ext.size() <= 12
			&& !ext.contains('/')
			&& !ext.contains('\\')) {
			return ext;
		}
	}
	const auto patterns = Core::MimeTypeForName(
		document->mimeString()).globPatterns();
	if (!patterns.isEmpty()) {
		const auto &first = patterns.front();
		if (const auto dot = first.lastIndexOf('.'); dot >= 0) {
			return first.mid(dot);
		}
	}
	if (document->isVideoFile()
		|| document->isVideoMessage()
		|| document->isAnimation()
		|| document->isGifv()) {
		return u".mp4"_q;
	} else if (document->isImage()) {
		return u".jpg"_q;
	} else if (document->isVoiceMessage()) {
		return u".ogg"_q;
	} else if (document->isAudioFile()) {
		return u".mp3"_q;
	}
	return u".bin"_q;
}

[[nodiscard]] QString ExportPhotoFile(
		not_null<PhotoData*> photo,
		const QImage &image,
		const QByteArray &bytes,
		QString *outMime = nullptr) {
	const auto base = MediaCacheDirectory()
		+ u"/photo_%1"_q.arg(photo->id);
	if (IsJpegBytes(bytes)) {
		if (outMime) {
			*outMime = u"image/jpeg"_q;
		}
		return WriteBytesToFile(base + u".jpg"_q, bytes);
	} else if (IsPngBytes(bytes)) {
		if (outMime) {
			*outMime = u"image/png"_q;
		}
		return WriteBytesToFile(base + u".png"_q, bytes);
	}
	if (outMime) {
		*outMime = u"image/jpeg"_q;
	}
	return WriteImageToFile(base + u".jpg"_q, image);
}

void PopulateInlineImage(MediaExportResult &result, QImage image) {
	if (image.isNull() && !result.path.isEmpty()) {
		image = Images::Read({ .path = result.path }).image;
	}
	if (image.isNull()) {
		return;
	}
	if (image.width() > kInlineImageMaxSide
		|| image.height() > kInlineImageMaxSide) {
		image = image.scaled(
			kInlineImageMaxSide,
			kInlineImageMaxSide,
			Qt::KeepAspectRatio,
			Qt::SmoothTransformation);
	}
	auto bytes = QByteArray();
	auto buffer = QBuffer(&bytes);
	buffer.open(QIODevice::WriteOnly);
	if (image.save(&buffer, "JPEG", 88)) {
		result.inlineImageBase64 = bytes.toBase64();
		result.inlineImageMime = u"image/jpeg"_q;
	}
}

} // namespace

QString MediaCacheDirectory() {
	const auto dir = QDir::tempPath() + u"/tdesktop_ai_media"_q;
	QDir().mkpath(dir);
	return dir;
}

void PruneMediaCacheDirectory() {
	auto dir = QDir(MediaCacheDirectory());
	const auto entries = dir.entryInfoList(
		QDir::Files | QDir::NoDotAndDotDot,
		QDir::Time); // Newest first.
	const auto now = QDateTime::currentSecsSinceEpoch();
	auto totalBytes = qint64(0);
	for (const auto &info : entries) {
		const auto age = now - info.lastModified().toSecsSinceEpoch();
		if (age > kMaxCacheAgeSeconds || totalBytes + info.size() > kMaxCacheBytes) {
			QFile::remove(info.absoluteFilePath());
		} else {
			totalBytes += info.size();
		}
	}
}

void ResolveMediaAsync(
		not_null<Main::Session*> session,
		not_null<HistoryItem*> item,
		bool downloadIfNeeded,
		int maxSizeMb,
		bool inlineImage,
		Fn<void(MediaExportResult)> done) {
	PruneMediaCacheDirectory();
	const auto media = item->media();
	if (!media) {
		done({ .ok = false, .error = u"message has no media"_q });
		return;
	}

	if (const auto photo = media->photo()) {
		const auto photoNotNull = not_null{ photo };
		const auto origin = item->fullId();
		const auto finishPhoto = [=](QImage image, const QByteArray &bytes) {
			auto mime = QString();
			const auto path = ExportPhotoFile(photoNotNull, image, bytes, &mime);
			if (path.isEmpty()) {
				done({ .ok = false, .error = u"failed to export photo"_q });
				return;
			}
			auto result = MediaExportResult{
				.ok = true,
				.kind = u"photo"_q,
				.path = path,
				.mime = mime,
				.size = QFileInfo(path).size(),
			};
			if (inlineImage) {
				PopulateInlineImage(result, std::move(image));
			}
			done(std::move(result));
		};

		if (const auto view = photo->activeMediaView()) {
			const auto bytes = view->imageBytes(Data::PhotoSize::Large);
			const auto img = view->image(Data::PhotoSize::Large);
			if (!bytes.isEmpty() || img) {
				finishPhoto(img ? img->original() : QImage(), bytes);
				return;
			}
		}

		const auto startDownload = [=] {
			if (!downloadIfNeeded) {
				done({
					.ok = false,
					.error = u"photo not cached locally (set download_if_needed=true)"_q,
				});
				return;
			}
			struct State {
				std::shared_ptr<Data::PhotoMedia> view;
				rpl::lifetime lifetime;
				base::Timer timeout;
				bool finished = false;
			};
			const auto state = std::make_shared<State>();
			state->view = photo->createMediaView();
			const auto complete = [=](MediaExportResult res) {
				if (state->finished) {
					return;
				}
				state->finished = true;
				state->timeout.cancel();
				state->timeout.setCallback(nullptr);
				state->lifetime.destroy();
				done(std::move(res));
			};
			state->timeout.setCallback([=] {
				complete({ .ok = false, .error = u"photo download timed out"_q });
			});
			state->timeout.callOnce(kDownloadTimeout);
			const auto checkReady = [=] {
				if (state->finished || !state->view) {
					return;
				}
				const auto bytes = state->view->imageBytes(
					Data::PhotoSize::Large);
				const auto img = state->view->image(Data::PhotoSize::Large);
				if (!bytes.isEmpty() || img) {
					auto mime = QString();
					const auto path = ExportPhotoFile(
						photoNotNull,
						img ? img->original() : QImage(),
						bytes,
						&mime);
					auto res = MediaExportResult{
						.ok = !path.isEmpty(),
						.error = path.isEmpty()
							? u"failed to export downloaded photo"_q
							: QString(),
						.kind = u"photo"_q,
						.path = path,
						.mime = mime,
						.size = path.isEmpty() ? 0 : QFileInfo(path).size(),
					};
					if (res.ok && inlineImage) {
						PopulateInlineImage(
							res,
							img ? img->original() : QImage());
					}
					complete(std::move(res));
				}
			};
			session->downloaderTaskFinished(
			) | rpl::on_next(checkReady, state->lifetime);
			state->view->wanted(Data::PhotoSize::Large, origin);
			checkReady();
		};

		const auto key = photo->location(Data::PhotoSize::Large)
			.file().cacheKey();
		if (key) {
			const auto weakSession = base::make_weak(session.get());
			session->data().cache().get(key, [=](QByteArray &&value) {
				crl::on_main([=, value = std::move(value)]() mutable {
					if (!weakSession) {
						done({ .ok = false, .error = u"session closed"_q });
						return;
					}
					if (!value.isEmpty() && !value.startsWith("partial:")) {
						auto img = Images::Read({ .content = value }).image;
						finishPhoto(std::move(img), value);
					} else {
						startDownload();
					}
				});
			});
		} else {
			startDownload();
		}
		return;
	}

	if (const auto document = media->document()) {
		const auto docNotNull = not_null{ document };
		const auto origin = item->fullId();
		const auto kind = document->isVideoFile()
			? u"video"_q
			: document->isVideoMessage()
			? u"video_note"_q
			: document->isAnimation()
			? u"animation"_q
			: document->isVoiceMessage()
			? u"voice"_q
			: document->isAudioFile()
			? u"audio"_q
			: document->isImage()
			? u"image_document"_q
			: u"document"_q;
		const auto mime = document->mimeString().isEmpty()
			? u"application/octet-stream"_q
			: document->mimeString();

		const auto finishDocPath = [=](const QString &path) {
			if (path.isEmpty() || !QFileInfo::exists(path)) {
				done({ .ok = false, .error = u"failed to locate exported file"_q });
				return;
			}
			auto result = MediaExportResult{
				.ok = true,
				.kind = kind,
				.path = QFileInfo(path).absoluteFilePath(),
				.mime = mime,
				.size = QFileInfo(path).size(),
			};
			if (inlineImage && document->isImage()) {
				PopulateInlineImage(result, QImage());
			}
			done(std::move(result));
		};

		const auto existing = document->filepath(true);
		if (!existing.isEmpty() && QFileInfo::exists(existing)) {
			finishDocPath(existing);
			return;
		}
		const auto targetPath = MediaCacheDirectory()
			+ u"/doc_%1%2"_q.arg(document->id).arg(DocumentExtension(docNotNull));
		if (QFileInfo::exists(targetPath)
			&& QFileInfo(targetPath).size() > 0
			&& (document->size <= 0
				|| QFileInfo(targetPath).size() == document->size)) {
			finishDocPath(targetPath);
			return;
		}
		if (const auto view = document->activeMediaView()
			; view && !view->bytes().isEmpty()) {
			finishDocPath(WriteBytesToFile(targetPath, view->bytes()));
			return;
		}

		const auto startDocDownload = [=] {
			if (!downloadIfNeeded) {
				done({
					.ok = false,
					.error = u"media not downloaded locally (set download_if_needed=true)"_q,
				});
				return;
			}
			const auto maxBytes = qint64(std::clamp(maxSizeMb, 1, 512))
				* 1024LL * 1024LL;
			if (document->size > maxBytes) {
				done({
					.ok = false,
					.error = u"file size (%1 MB) exceeds max_size_mb (%2 MB)"_q
						.arg(document->size / (1024 * 1024))
						.arg(maxSizeMb),
				});
				return;
			}
			struct State {
				rpl::lifetime lifetime;
				base::Timer timeout;
				bool finished = false;
			};
			const auto state = std::make_shared<State>();
			const auto complete = [=](MediaExportResult res) {
				if (state->finished) {
					return;
				}
				state->finished = true;
				state->timeout.cancel();
				state->timeout.setCallback(nullptr);
				state->lifetime.destroy();
				done(std::move(res));
			};
			state->timeout.setCallback([=] {
				complete({ .ok = false, .error = u"file download timed out"_q });
			});
			state->timeout.callOnce(kDownloadTimeout);
			const auto checkReady = [=] {
				if (state->finished) {
					return;
				}
				const auto fp = document->filepath(true);
				const auto chosen = (!fp.isEmpty() && QFileInfo::exists(fp))
					? fp
					: (QFileInfo::exists(targetPath)
						&& !document->loading()
						&& QFileInfo(targetPath).size() > 0)
					? targetPath
					: QString();
				if (!chosen.isEmpty()) {
					auto res = MediaExportResult{
						.ok = true,
						.kind = kind,
						.path = QFileInfo(chosen).absoluteFilePath(),
						.mime = mime,
						.size = QFileInfo(chosen).size(),
					};
					if (inlineImage && document->isImage()) {
						PopulateInlineImage(res, QImage());
					}
					complete(std::move(res));
				}
			};
			session->downloaderTaskFinished(
			) | rpl::on_next(checkReady, state->lifetime);
			document->save(origin, targetPath);
			checkReady();
		};

		if (const auto key = document->cacheKey()) {
			const auto weakSession = base::make_weak(session.get());
			session->data().cache().get(key, [=](QByteArray &&value) {
				crl::on_main([=, value = std::move(value)]() mutable {
					if (!weakSession) {
						done({ .ok = false, .error = u"session closed"_q });
						return;
					}
					if (!value.isEmpty() && !value.startsWith("partial:")) {
						finishDocPath(WriteBytesToFile(targetPath, value));
					} else {
						startDocDownload();
					}
				});
			});
		} else {
			startDocDownload();
		}
		return;
	}

	done({ .ok = false, .error = u"unsupported media type for export"_q });
}

void OcrMediaAsync(
		not_null<Main::Session*> session,
		not_null<HistoryItem*> item,
		Fn<void(OcrResult)> done) {
	if (!Platform::TextRecognition::IsAvailable()) {
		done({ .ok = false, .error = u"platform OCR not available"_q });
		return;
	}
	ResolveMediaAsync(
		session,
		item,
		true,
		25,
		false,
		[done = std::move(done)](MediaExportResult media) mutable {
			if (!media.ok) {
				done({ .ok = false, .error = media.error });
				return;
			}
			const auto path = media.path;
			crl::async([path, done = std::move(done)]() mutable {
				const auto image = Images::Read({ .path = path }).image;
				if (image.isNull()) {
					crl::on_main([done = std::move(done)] {
						done({ .ok = false, .error = u"failed to decode image for OCR"_q });
					});
					return;
				}
				const auto res = Platform::TextRecognition::RecognizeText(image);
				const auto text = res.success
					? Media::View::RecognizedText(res)
					: QString();
				crl::on_main([path, text, ok = res.success, done = std::move(done)] {
					done({
						.ok = ok,
						.error = ok ? QString() : u"OCR failed"_q,
						.text = text,
						.path = path,
					});
				});
			});
		});
}

} // namespace AiBridge
