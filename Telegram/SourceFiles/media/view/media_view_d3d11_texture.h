/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#ifdef Q_OS_WIN

#include <QtCore/QSize>

#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0) && !defined DESKTOP_APP_DISABLE_PRIVATE_QT_API

class QRhi;
class QRhiTexture;

namespace Media::Streaming {
struct NativeFrame;
} // namespace Media::Streaming

namespace Media::View {

class D3D11TextureCache final {
public:
	D3D11TextureCache();
	~D3D11TextureCache();

	void attach(not_null<QRhi*> rhi);
	[[nodiscard]] bool createTextures(
		not_null<QRhi*> rhi,
		const Streaming::NativeFrame &frame,
		QRhiTexture **yTexture,
		QRhiTexture **uvTexture,
		QSize *lumaSize,
		QSize *chromaSize);
	void clear();

private:
	struct Entry;
	std::vector<Entry> _entries;

};

} // namespace Media::View

#endif // Qt >= 6.7 && !DESKTOP_APP_DISABLE_PRIVATE_QT_API

#endif // Q_OS_WIN
