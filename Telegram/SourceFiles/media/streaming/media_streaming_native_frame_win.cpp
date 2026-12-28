/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "media/streaming/media_streaming_native_frame_win.h"

#ifdef Q_OS_WIN

#include "base/platform/win/base_windows_winrt.h"
#include "media/streaming/media_streaming_common.h"

#include <d3d11_4.h>
#include <dxgi1_2.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
} // extern "C"

namespace Media::Streaming {
namespace {

std::atomic<uint64> NativeFramesAdapter = 0;

struct SharedTexture final : NativeTexture {
	~SharedTexture() {
		av_buffer_unref(&deviceRef);
	}

	AVBufferRef *deviceRef = nullptr;
	AVD3D11VADeviceContext *device = nullptr;
	winrt::com_ptr<ID3D11DeviceContext4> context;
	winrt::com_ptr<ID3D11Texture2D> texture;
	winrt::com_ptr<ID3D11Fence> fence;
	winrt::handle fenceOwner;
};

[[nodiscard]] auto Lock(not_null<AVD3D11VADeviceContext*> device) {
	device->lock(device->lock_ctx);
	return gsl::finally([=] {
		device->unlock(device->lock_ctx);
	});
}

[[nodiscard]] D3D11_TEXTURE2D_DESC TextureDescription(QSize size) {
	return {
		.Width = UINT(size.width() + 1) & ~1U,
		.Height = UINT(size.height() + 1) & ~1U,
		.MipLevels = 1,
		.ArraySize = 1,
		.Format = DXGI_FORMAT_NV12,
		.SampleDesc = { .Count = 1 },
	};
}

[[nodiscard]] std::shared_ptr<SharedTexture> CreateSharedTexture(
		not_null<AVHWFramesContext*> frames,
		QSize size) {
	auto result = std::make_shared<SharedTexture>();
	result->size = size;
	result->deviceRef = av_buffer_ref(frames->device_ref);
	result->device = static_cast<AVD3D11VADeviceContext*>(
		frames->device_ctx->hwctx);
	if (!result->deviceRef) {
		return nullptr;
	}
	const auto device = result->device->device;
	auto device5 = winrt::com_ptr<ID3D11Device5>();
	auto resource = winrt::com_ptr<IDXGIResource>();
	auto description = TextureDescription(size);
	description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	description.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
	const auto created = SUCCEEDED(device->QueryInterface(
			__uuidof(ID3D11Device5),
			device5.put_void()))
		&& SUCCEEDED(result->device->device_context->QueryInterface(
			__uuidof(ID3D11DeviceContext4),
			result->context.put_void()))
		&& SUCCEEDED(device->CreateTexture2D(
			&description,
			nullptr,
			result->texture.put()))
		&& SUCCEEDED(result->texture->QueryInterface(
			__uuidof(IDXGIResource),
			resource.put_void()))
		&& SUCCEEDED(resource->GetSharedHandle(&result->textureHandle))
		&& SUCCEEDED(device5->CreateFence(
			0,
			D3D11_FENCE_FLAG_SHARED,
			__uuidof(ID3D11Fence),
			result->fence.put_void()))
		&& SUCCEEDED(result->fence->CreateSharedHandle(
			nullptr,
			GENERIC_ALL,
			nullptr,
			result->fenceOwner.put()));
	result->fenceHandle = result->fenceOwner.get();
	return created ? result : nullptr;
}

} // namespace

void SetNativeFramesAdapter(uint64 luid) {
	NativeFramesAdapter = luid;
}

uint64 AdapterLuid(ID3D11Device *device) {
	auto dxgi = winrt::com_ptr<IDXGIDevice>();
	auto adapter = winrt::com_ptr<IDXGIAdapter>();
	auto description = DXGI_ADAPTER_DESC();
	if (!device
		|| FAILED(device->QueryInterface(
			__uuidof(IDXGIDevice),
			dxgi.put_void()))
		|| FAILED(dxgi->GetAdapter(adapter.put()))
		|| FAILED(adapter->GetDesc(&description))) {
		return 0;
	}
	const auto &luid = description.AdapterLuid;
	return (uint64(uint32(luid.HighPart)) << 32) | uint64(luid.LowPart);
}

bool CopyToNativeFrame(not_null<const AVFrame*> decoded, NativeFrame &frame) {
	const auto adapter = NativeFramesAdapter.load();
	if (!adapter || decoded->format != AV_PIX_FMT_D3D11) {
		return false;
	}
	const auto frames = reinterpret_cast<AVHWFramesContext*>(
		decoded->hw_frames_ctx->data);
	const auto device = static_cast<AVD3D11VADeviceContext*>(
		frames->device_ctx->hwctx);
	if (frames->sw_format != AV_PIX_FMT_NV12
		|| AdapterLuid(device->device) != adapter) {
		return false;
	}
	const auto size = QSize(decoded->width, decoded->height);
	auto texture = std::static_pointer_cast<SharedTexture>(frame.texture);
	if (!texture || texture->device != device || texture->size != size) {
		texture = CreateSharedTexture(frames, size);
		if (!texture) {
			LOG(("Video Error: Could not share a texture, using memory."));
			SetNativeFramesAdapter(0);
			return false;
		}
	}
	const auto description = TextureDescription(size);
	const auto box = D3D11_BOX{
		.right = description.Width,
		.bottom = description.Height,
		.back = 1,
	};
	const auto lock = Lock(device);
	texture->context->CopySubresourceRegion(
		texture->texture.get(),
		0,
		0,
		0,
		0,
		reinterpret_cast<ID3D11Texture2D*>(decoded->data[0]),
		UINT(reinterpret_cast<intptr_t>(decoded->data[1])),
		&box);
	const auto signaled = texture->context->Signal(
		texture->fence.get(),
		++texture->fenceValue);
	texture->context->Flush();
	if (FAILED(signaled)) {
		return false;
	}
	frame.size = size;
	frame.chromaSize = {
		(size.width() + 1) / 2,
		(size.height() + 1) / 2,
	};
	frame.texture = std::move(texture);
	return true;
}

QImage ReadNativeFrame(
		const NativeFrame &frame,
		Fn<QImage(const FrameYUV&)> convert) {
	const auto texture = static_cast<SharedTexture*>(frame.texture.get());
	auto description = TextureDescription(frame.size);
	description.Usage = D3D11_USAGE_STAGING;
	description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

	const auto lock = Lock(texture->device);
	const auto context = texture->context.get();
	auto staging = winrt::com_ptr<ID3D11Texture2D>();
	auto mapped = D3D11_MAPPED_SUBRESOURCE();
	if (FAILED(texture->device->device->CreateTexture2D(
			&description,
			nullptr,
			staging.put()))) {
		return QImage();
	}
	context->CopyResource(staging.get(), texture->texture.get());
	if (FAILED(context->Map(
			staging.get(),
			0,
			D3D11_MAP_READ,
			0,
			&mapped))) {
		return QImage();
	}
	const auto stride = int(mapped.RowPitch);
	const auto data = static_cast<const uchar*>(mapped.pData);
	auto result = convert({
		.size = frame.size,
		.chromaSize = frame.chromaSize,
		.y = { .data = data, .stride = stride },
		.u = {
			.data = data + size_t(stride) * description.Height,
			.stride = stride,
		},
	});
	context->Unmap(staging.get(), 0);
	return result;
}

} // namespace Media::Streaming

#endif // Q_OS_WIN
