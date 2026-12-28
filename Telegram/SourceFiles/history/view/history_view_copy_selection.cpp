/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "history/view/history_view_copy_selection.h"

#include "base/qt_signal_producer.h"
#include "base/weak_ptr.h"
#include "core/mime_type.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_photo.h"
#include "data/data_photo_media.h"
#include "data/data_session.h"
#include "iv/iv_rich_message_html_export.h"
#include "lang/lang_keys.h"
#include "main/main_account.h"
#include "main/main_session.h"
#include "media/view/media_view_recognition_selection.h"
#include "platform/platform_specific.h"
#include "platform/platform_text_recognition.h"
#include "storage/cache/storage_cache_database.h"
#include "ui/controls/text_copied_toast.h"
#include "ui/image/image.h"
#include "ui/text/text_utilities.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QMimeData>
#include <QtCore/QUrl>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <kurlmimedata.h>

namespace HistoryView {
namespace {

constexpr auto kMaxRecognitionsInFlight = 2;

auto RecognitionsInFlight = 0;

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

[[nodiscard]] QImage LoadedLargeImage(not_null<PhotoData*> photo) {
	if (const auto media = photo->activeMediaView()) {
		if (const auto image = media->image(Data::PhotoSize::Large)) {
			return image->original();
		}
	}
	return QImage();
}

[[nodiscard]] QByteArray LoadedLargeBytes(not_null<PhotoData*> photo) {
	if (const auto media = photo->activeMediaView()) {
		return media->imageBytes(Data::PhotoSize::Large);
	}
	return QByteArray();
}

[[nodiscard]] QImage ReadCachedImage(QByteArray bytes, bool webFile) {
	auto image = Images::Read({ .content = std::move(bytes) }).image;
	if (webFile && image.format() == QImage::Format_ARGB32) {
		image = Images::Opaque(std::move(image));
	}
	const auto limit = PhotoData::SideLimit();
	if (image.width() > limit || image.height() > limit) {
		image = image.scaled(
			limit,
			limit,
			Qt::KeepAspectRatio,
			Qt::SmoothTransformation);
	}
	return image;
}

[[nodiscard]] QString CopiedMediaDirectory() {
	const auto dir = QDir::tempPath() + u"/tdesktop_copied_media"_q;
	QDir().mkpath(dir);
	return dir;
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
	if (!file.open(QIODevice::WriteOnly)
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
	if (!image.save(path, "JPG", 95)) {
		return QString();
	}
	return info.absoluteFilePath();
}

[[nodiscard]] QString ExportPhotoToFile(
		not_null<PhotoData*> photo,
		const QImage &image,
		const QByteArray &bytes) {
	const auto base = CopiedMediaDirectory()
		+ u"/photo_%1"_q.arg(photo->id);
	if (IsJpegBytes(bytes)) {
		return WriteBytesToFile(base + u".jpg"_q, bytes);
	} else if (IsPngBytes(bytes)) {
		return WriteBytesToFile(base + u".png"_q, bytes);
	}
	return WriteImageToFile(base + u".jpg"_q, image);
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

[[nodiscard]] QString ExportDocumentToFile(
		not_null<DocumentData*> document,
		const QByteArray &bytes) {
	auto safeName = QFileInfo(document->filename()).fileName().trimmed();
	for (auto &ch : safeName) {
		if (ch == '/' || ch == '\\' || ch == ':' || ch.unicode() < 32) {
			ch = '_';
		}
	}
	const auto fileName = (!safeName.isEmpty() && safeName.size() <= 120)
		? u"doc_%1_%2"_q.arg(document->id).arg(safeName)
		: u"doc_%1%2"_q.arg(document->id).arg(DocumentExtension(document));
	const auto path = CopiedMediaDirectory() + '/' + fileName;
	return WriteBytesToFile(path, bytes);
}

class SelectionCopy final : public base::has_weak_ptr {
public:
	SelectionCopy(
		std::shared_ptr<Ui::Show> show,
		not_null<Main::Session*> session,
		HistorySelectedTextParts &&text,
		Iv::RichPageBlocksSlice &&richBlocks,
		bool withImageText);

	[[nodiscard]] bool ready() const;
	void start();
	void complete();

private:
	struct Photo {
		not_null<PhotoData*> photo;
		QImage image;
		QByteArray bytes;
		QString path;
		Storage::Cache::Key key;
		bool webFile = false;
		bool isJpeg = false;
		bool reading = false;
		bool recognizing = false;
		bool recognized = false;
		bool resolved = false;
	};

	struct Document {
		not_null<DocumentData*> document;
		QString path;
		Storage::Cache::Key key;
		bool reading = false;
		bool resolved = false;
	};

	[[nodiscard]] Media::View::RecognitionId recognitionId(
		not_null<PhotoData*> photo) const;
	[[nodiscard]] const Media::View::RecognitionResult *cached(
		not_null<PhotoData*> photo) const;
	[[nodiscard]] bool hasPhoto(not_null<PhotoData*> photo) const;
	[[nodiscard]] bool hasDocument(not_null<DocumentData*> document) const;
	void setBlock(
		not_null<PhotoData*> photo,
		const Media::View::RecognitionResult &result);
	void photoCacheRead(int index, QByteArray &&bytes);
	void documentCacheRead(int index, QByteArray &&bytes);
	void check();
	void recognize(int index);
	void finishIfResolved();

	static void Recognized(
		const base::weak_ptr<SelectionCopy> &weak,
		int index,
		Media::View::RecognitionId id,
		std::optional<Media::View::RecognitionResult> &&result);

	const std::shared_ptr<Ui::Show> _show;
	const not_null<Main::Session*> _session;
	const int64 _clipboardChangeCount = 0;
	const bool _withImageText = false;
	HistorySelectedTextParts _text;
	Iv::RichPageBlocksSlice _richBlocks;
	std::vector<Photo> _photos;
	std::vector<Document> _documents;
	base::flat_map<not_null<PhotoData*>, QString> _blocks;
	std::unique_ptr<Ui::TextCopiedToastPending> _toast;
	rpl::lifetime _lifetime;

};

[[nodiscard]] std::unique_ptr<SelectionCopy> &PendingCopy() {
	static auto result = std::unique_ptr<SelectionCopy>();
	return result;
}

SelectionCopy::SelectionCopy(
	std::shared_ptr<Ui::Show> show,
	not_null<Main::Session*> session,
	HistorySelectedTextParts &&text,
	Iv::RichPageBlocksSlice &&richBlocks,
	bool withImageText)
: _show(std::move(show))
, _session(session)
, _clipboardChangeCount(Platform::ClipboardChangeCount())
, _withImageText(withImageText)
, _text(std::move(text))
, _richBlocks(std::move(richBlocks)) {
	const auto large = Data::PhotoSize::Large;
	for (const auto &slot : _text.images) {
		if (slot.photo) {
			const auto photo = not_null{ slot.photo };
			if (hasPhoto(photo)) {
				continue;
			}
			auto entry = Photo{ .photo = photo };
			if (_withImageText) {
				if (const auto result = cached(photo)) {
					entry.recognized = true;
					setBlock(photo, *result);
				}
			} else {
				entry.recognized = true;
			}
			const auto &file = photo->location(large).file();
			entry.webFile = v::is<WebFileLocation>(file.data);
			entry.image = LoadedLargeImage(photo);
			entry.bytes = LoadedLargeBytes(photo);
			if (!entry.bytes.isEmpty() && entry.image.isNull()) {
				entry.image = ReadCachedImage(entry.bytes, entry.webFile);
			}
			if (!entry.image.isNull() || !entry.bytes.isEmpty()) {
				entry.isJpeg = IsJpegBytes(entry.bytes);
				entry.path = ExportPhotoToFile(photo, entry.image, entry.bytes);
				entry.resolved = entry.recognized;
			} else {
				entry.key = file.cacheKey();
				if (!entry.key) {
					entry.resolved = true;
				}
			}
			_photos.push_back(std::move(entry));
		} else if (slot.document) {
			const auto document = not_null{ slot.document };
			if (hasDocument(document)) {
				continue;
			}
			auto entry = Document{ .document = document };
			const auto existing = document->filepath(true);
			if (!existing.isEmpty() && QFileInfo::exists(existing)) {
				entry.path = QFileInfo(existing).absoluteFilePath();
				entry.resolved = true;
			} else if (const auto media = document->activeMediaView()
				; media && !media->bytes().isEmpty()) {
				entry.path = ExportDocumentToFile(document, media->bytes());
				entry.resolved = true;
			} else {
				entry.key = document->cacheKey();
				entry.resolved = !entry.key;
			}
			_documents.push_back(std::move(entry));
		}
	}
}

bool SelectionCopy::ready() const {
	return ranges::all_of(_photos, &Photo::resolved)
		&& ranges::all_of(_documents, &Document::resolved);
}

void SelectionCopy::start() {
	if (_withImageText) {
		_toast = std::make_unique<Ui::TextCopiedToastPending>(_show);
	}
	rpl::merge(
		_session->account().sessionChanges() | rpl::to_empty,
		base::qt_signal_producer(
			QGuiApplication::clipboard(),
			&QClipboard::changed
		) | rpl::filter([](QClipboard::Mode mode) {
			return (mode == QClipboard::Clipboard);
		}) | rpl::to_empty
	) | rpl::on_next([] {
		PendingCopy() = nullptr;
	}, _lifetime);
	const auto weak = base::make_weak(this);
	for (auto i = 0, count = int(_photos.size()); i != count; ++i) {
		auto &entry = _photos[i];
		if (entry.resolved
			|| !entry.image.isNull()
			|| !entry.path.isEmpty()
			|| !entry.key) {
			continue;
		}
		entry.reading = true;
		_session->data().cache().get(entry.key, [=](QByteArray &&value) {
			crl::on_main(weak, [=, value = std::move(value)]() mutable {
				photoCacheRead(i, std::move(value));
			});
		});
	}
	for (auto i = 0, count = int(_documents.size()); i != count; ++i) {
		auto &entry = _documents[i];
		if (entry.resolved || !entry.path.isEmpty() || !entry.key) {
			continue;
		}
		entry.reading = true;
		_session->data().cache().get(entry.key, [=](QByteArray &&value) {
			crl::on_main(weak, [=, value = std::move(value)]() mutable {
				documentCacheRead(i, std::move(value));
			});
		});
	}
	check();
}

void SelectionCopy::complete() {
	_lifetime.destroy();
	auto photoPaths = base::flat_map<not_null<PhotoData*>, QString>();
	auto photoEntries = base::flat_map<not_null<PhotoData*>, const Photo*>();
	for (const auto &entry : _photos) {
		photoEntries.emplace(entry.photo, &entry);
		if (!entry.path.isEmpty()) {
			photoPaths.emplace(entry.photo, entry.path);
		}
	}
	auto documentPaths = base::flat_map<not_null<DocumentData*>, QString>();
	auto documentEntries = base::flat_map<
		not_null<DocumentData*>,
		const Document*>();
	for (const auto &entry : _documents) {
		documentEntries.emplace(entry.document, &entry);
		if (!entry.path.isEmpty()) {
			documentPaths.emplace(entry.document, entry.path);
		}
	}
	const auto text = _text.composed(_blocks, photoPaths, documentPaths);

	auto seenPaths = base::flat_set<QString>();
	auto filePaths = std::vector<QString>();
	const Photo *singlePhoto = nullptr;
	const Document *singleDocument = nullptr;
	for (const auto &slot : _text.images) {
		if (slot.photo) {
			const auto it = photoEntries.find(not_null{ slot.photo });
			if (it != end(photoEntries) && !it->second->path.isEmpty()) {
				if (seenPaths.emplace(it->second->path).second) {
					filePaths.push_back(it->second->path);
					singlePhoto = it->second;
					singleDocument = nullptr;
				}
			}
		} else if (slot.document) {
			const auto it = documentEntries.find(not_null{ slot.document });
			if (it != end(documentEntries) && !it->second->path.isEmpty()) {
				if (seenPaths.emplace(it->second->path).second) {
					filePaths.push_back(it->second->path);
					singleDocument = it->second;
					singlePhoto = nullptr;
				}
			}
		}
	}

	if ((text.empty() && filePaths.empty())
		|| Platform::ClipboardChangeCount() != _clipboardChangeCount) {
		return;
	}
	// When the selection includes message text (e.g. multiple messages or a
	// caption alongside a file/photo), attaching file URLs or raw image data
	// causes macOS / Chromium / AI chatboxes to paste ONLY the file/image and
	// discard all the text. Keep pure text (with inline local file paths) for
	// mixed selections, and attach raw image/file URLs only for media-only copy.
	const auto hasSubstantiveText = ranges::any_of(
		_text.texts,
		[](const TextForMimeData &part) {
			return !part.expanded.trimmed().isEmpty();
		});
	if (filePaths.empty() || hasSubstantiveText) {
		Iv::SetRichBlocksClipboard(text, std::move(_richBlocks), _session);
	} else {
		auto mimeData = !text.empty()
			? TextUtilities::MimeDataFromText(text)
			: std::make_unique<QMimeData>();
		if (!mimeData) {
			mimeData = std::make_unique<QMimeData>();
		}
		auto attachedImage = false;
		if (filePaths.size() == 1 && singlePhoto && !singlePhoto->image.isNull()) {
			mimeData->setImageData(singlePhoto->image);
			if (singlePhoto->isJpeg && !singlePhoto->bytes.isEmpty()) {
				mimeData->setData(u"image/jpeg"_q, singlePhoto->bytes);
				mimeData->setData(u"application/x-td-use-jpeg"_q, "1");
			}
			attachedImage = true;
		} else if (filePaths.size() == 1
			&& singleDocument
			&& singleDocument->document->isImage()) {
			auto image = Images::Read({ .path = filePaths.front() }).image;
			if (!image.isNull()) {
				mimeData->setImageData(std::move(image));
				attachedImage = true;
			}
		}
		if (!attachedImage) {
			auto urls = QList<QUrl>();
			urls.reserve(int(filePaths.size()));
			for (const auto &path : filePaths) {
				urls.push_back(QUrl::fromLocalFile(path));
			}
			mimeData->setUrls(std::move(urls));
			KUrlMimeData::exportUrlsToPortal(mimeData.get());
		}
		QGuiApplication::clipboard()->setMimeData(mimeData.release());
	}
	if (_toast) {
		_toast->finished();
	} else if (_withImageText) {
		Ui::ShowTextCopiedToast(_show);
	}
}

Media::View::RecognitionId SelectionCopy::recognitionId(
		not_null<PhotoData*> photo) const {
	return {
		.sessionUniqueId = _session->uniqueId(),
		.photoId = photo->id,
		.documentId = DocumentId(),
	};
}

const Media::View::RecognitionResult *SelectionCopy::cached(
		not_null<PhotoData*> photo) const {
	const auto cache = Media::View::RecognitionCache();
	if (!cache) {
		return nullptr;
	}
	const auto i = cache->find(recognitionId(photo));
	return (i != end(*cache)) ? &i->second : nullptr;
}

bool SelectionCopy::hasPhoto(not_null<PhotoData*> photo) const {
	return ranges::contains(_photos, photo, &Photo::photo);
}

bool SelectionCopy::hasDocument(not_null<DocumentData*> document) const {
	return ranges::contains(_documents, document, &Document::document);
}

void SelectionCopy::setBlock(
		not_null<PhotoData*> photo,
		const Media::View::RecognitionResult &result) {
	if (!result.success) {
		return;
	}
	const auto text = Media::View::RecognizedText(result);
	if (!text.isEmpty()) {
		_blocks[photo] = tr::lng_context_copy_text_from_image(tr::now)
			+ '\n'
			+ text;
	}
}

void SelectionCopy::photoCacheRead(int index, QByteArray &&bytes) {
	auto &entry = _photos[index];
	if (entry.resolved) {
		return;
	}
	entry.reading = false;
	if (!bytes.isEmpty() && !bytes.startsWith("partial:")) {
		entry.image = ReadCachedImage(bytes, entry.webFile);
		entry.isJpeg = IsJpegBytes(bytes);
		entry.path = ExportPhotoToFile(entry.photo, entry.image, bytes);
		entry.bytes = std::move(bytes);
	}
	if (!_withImageText || entry.recognized || entry.image.isNull()) {
		entry.resolved = true;
	}
	check();
}

void SelectionCopy::documentCacheRead(int index, QByteArray &&bytes) {
	auto &entry = _documents[index];
	if (entry.resolved) {
		return;
	}
	entry.reading = false;
	if (!bytes.isEmpty() && !bytes.startsWith("partial:")) {
		entry.path = ExportDocumentToFile(entry.document, bytes);
	}
	entry.resolved = true;
	check();
}

void SelectionCopy::check() {
	if (_withImageText) {
		for (auto i = 0, count = int(_photos.size()); i != count; ++i) {
			auto &entry = _photos[i];
			if (entry.resolved || entry.reading) {
				continue;
			} else if (const auto result = cached(entry.photo)) {
				entry.recognized = true;
				entry.resolved = true;
				setBlock(entry.photo, *result);
			} else if (!entry.recognizing
				&& RecognitionsInFlight < kMaxRecognitionsInFlight) {
				recognize(i);
			}
		}
	}
	finishIfResolved();
}

void SelectionCopy::recognize(int index) {
	auto &entry = _photos[index];
	entry.recognizing = true;
	++RecognitionsInFlight;
	crl::async([
		weak = base::make_weak(this),
		index,
		id = recognitionId(entry.photo),
		image = entry.image,
		bytes = entry.bytes,
		webFile = entry.webFile
	]() mutable {
		if (image.isNull()) {
			image = ReadCachedImage(std::move(bytes), webFile);
		}
		auto result = std::optional<Media::View::RecognitionResult>();
		if (!image.isNull()) {
			result = Platform::TextRecognition::RecognizeText(image);
		}
		crl::on_main([
			weak = std::move(weak),
			index,
			id,
			result = std::move(result)
		]() mutable {
			Recognized(weak, index, id, std::move(result));
		});
	});
}

void SelectionCopy::Recognized(
		const base::weak_ptr<SelectionCopy> &weak,
		int index,
		Media::View::RecognitionId id,
		std::optional<Media::View::RecognitionResult> &&result) {
	--RecognitionsInFlight;
	if (const auto strong = weak.get()) {
		strong->_photos[index].recognizing = false;
	}
	if (!result) {
		if (const auto strong = weak.get()) {
			strong->_photos[index].recognized = true;
			strong->_photos[index].resolved = true;
		}
	} else if (const auto cache = Media::View::RecognitionCache()) {
		(*cache)[id] = std::move(*result);
	}
	if (const auto current = PendingCopy().get()) {
		current->check();
	}
}

void SelectionCopy::finishIfResolved() {
	if (!ready()) {
		return;
	}
	const auto self = base::take(PendingCopy());
	self->complete();
}

} // namespace

void CopySelection(CopySelectionArgs &&args) {
	if (args.text.images.empty()) {
		const auto text = args.text.composed();
		if (text.empty()) {
			return;
		}
		PendingCopy() = nullptr;
		Iv::SetRichBlocksClipboard(
			text,
			std::move(args.blocks),
			args.session);
		return;
	}
	PendingCopy() = nullptr;
	auto copy = std::make_unique<SelectionCopy>(
		std::move(args.show),
		args.session,
		std::move(args.text),
		std::move(args.blocks),
		args.withImageText);
	if (copy->ready()) {
		copy->complete();
		return;
	}
	const auto raw = copy.get();
	PendingCopy() = std::move(copy);
	raw->start();
}

bool IsCopyWithImageTextShortcut(
		not_null<QKeyEvent*> e,
		not_null<Main::Session*> session) {
	const auto modifiers = e->modifiers() & ~Qt::KeypadModifier;
	return (e->key() == Qt::Key_C)
		&& (modifiers == (Qt::ControlModifier | Qt::ShiftModifier))
		&& !e->isAutoRepeat()
		&& !session->supportMode()
		&& Platform::TextRecognition::IsAvailable();
}

} // namespace HistoryView
