/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "media/view/media_view_d3d11_texture.h"

#ifdef Q_OS_WIN

#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0) && !defined DESKTOP_APP_DISABLE_PRIVATE_QT_API

#include "base/platform/win/base_windows_winrt.h"
#include "media/streaming/media_streaming_common.h"
#include "media/streaming/media_streaming_native_frame_win.h"

#include <rhi/qrhi.h>

#include <d3d11_4.h>

namespace Media::View {
namespace {

[[nodiscard]] const QRhiD3D11NativeHandles *Handles(not_null<QRhi*> rhi) {
	return (rhi->backend() == QRhi::D3D11)
		? static_cast<const QRhiD3D11NativeHandles*>(rhi->nativeHandles())
		: nullptr;
}

} // namespace

struct D3D11TextureCache::Entry {
	std::weak_ptr<Streaming::NativeTexture> source;
	winrt::com_ptr<ID3D11Texture2D> texture;
	winrt::com_ptr<ID3D11Fence> fence;
};

D3D11TextureCache::D3D11TextureCache() = default;

D3D11TextureCache::~D3D11TextureCache() = default;

void D3D11TextureCache::attach(not_null<QRhi*> rhi) {
	if (const auto handles = Handles(rhi)) {
		Streaming::SetNativeFramesAdapter(Streaming::AdapterLuid(
			static_cast<ID3D11Device*>(handles->dev)));
	}
}

bool D3D11TextureCache::createTextures(
		not_null<QRhi*> rhi,
		const Streaming::NativeFrame &frame,
		QRhiTexture **yTexture,
		QRhiTexture **uvTexture,
		QSize *lumaSize,
		QSize *chromaSize) {
	const auto handles = Handles(rhi);
	if (!handles || !frame.texture) {
		return false;
	}
	_entries.erase(ranges::remove_if(_entries, [](const Entry &entry) {
		return entry.source.expired();
	}), end(_entries));

	auto i = ranges::find(_entries, frame.texture, [](const Entry &entry) {
		return entry.source.lock();
	});
	if (i == end(_entries)) {
		const auto device = static_cast<ID3D11Device*>(handles->dev);
		auto entry = Entry{ .source = frame.texture };
		auto device5 = winrt::com_ptr<ID3D11Device5>();
		if (FAILED(device->QueryInterface(
				__uuidof(ID3D11Device5),
				device5.put_void()))
			|| FAILED(device->OpenSharedResource(
				frame.texture->textureHandle,
				__uuidof(ID3D11Texture2D),
				entry.texture.put_void()))
			|| FAILED(device5->OpenSharedFence(
				frame.texture->fenceHandle,
				__uuidof(ID3D11Fence),
				entry.fence.put_void()))) {
			LOG(("Video Error: Could not open a texture, using memory."));
			Streaming::SetNativeFramesAdapter(0);
			return false;
		}
		_entries.push_back(std::move(entry));
		i = end(_entries) - 1;
	}
	auto context = winrt::com_ptr<ID3D11DeviceContext4>();
	if (FAILED(static_cast<ID3D11DeviceContext*>(
			handles->context)->QueryInterface(
				__uuidof(ID3D11DeviceContext4),
				context.put_void()))
		|| FAILED(context->Wait(
			i->fence.get(),
			frame.texture->fenceValue))) {
		Streaming::SetNativeFramesAdapter(0);
		return false;
	}

	const auto create = [&](
			QRhiTexture **texture,
			QRhiTexture::Format format,
			QSize size) {
		if (!*texture || (*texture)->pixelSize() != size) {
			delete *texture;
			*texture = rhi->newTexture(format, size);
		}
		return (*texture)->createFrom({ quint64(i->texture.get()), 0 });
	};
	*lumaSize = frame.size;
	*chromaSize = frame.chromaSize;
	return create(yTexture, QRhiTexture::R8, *lumaSize)
		&& create(uvTexture, QRhiTexture::RG8, *chromaSize);
}

void D3D11TextureCache::clear() {
	_entries.clear();
}

} // namespace Media::View

#endif // Qt >= 6.7 && !DESKTOP_APP_DISABLE_PRIVATE_QT_API
#endif // Q_OS_WIN
