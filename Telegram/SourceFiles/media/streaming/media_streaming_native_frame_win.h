/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#ifdef Q_OS_WIN

#include <QtCore/QSize>
#include <QtGui/QImage>

struct AVFrame;
struct ID3D11Device;

namespace Media::Streaming {

struct FrameYUV;
struct NativeFrame;

struct NativeTexture {
	virtual ~NativeTexture() = default;

	void *textureHandle = nullptr;
	void *fenceHandle = nullptr;
	uint64 fenceValue = 0;
	QSize size;
};

// Frames stay in the video memory only when decoded on this adapter.
void SetNativeFramesAdapter(uint64 luid);
[[nodiscard]] uint64 AdapterLuid(ID3D11Device *device);

[[nodiscard]] bool CopyToNativeFrame(
	not_null<const AVFrame*> decoded,
	NativeFrame &frame);
[[nodiscard]] QImage ReadNativeFrame(
	const NativeFrame &frame,
	Fn<QImage(const FrameYUV&)> convert);

} // namespace Media::Streaming

#endif // Q_OS_WIN
