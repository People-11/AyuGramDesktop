// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/features/scroll_probe/scroll_probe.h"

#include "ui/effects/animations.h"
#include "ui/widgets/elastic_scroll.h"

#include <QtCore/QAbstractEventDispatcher>
#include <QtCore/QDir>
#include <QtCore/QUrlQuery>
#include <QtGui/QWheelEvent>
#include <QtGui/QWindow>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QNetworkProxy>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtWidgets/QAbstractScrollArea>

#include <array>
#include <atomic>
#include <mutex>
#include <thread>
#include <typeinfo>

#include <windows.h>
#include <dxgi.h>
#include <intrin.h>
#include <wrl/client.h>

namespace AyuFeatures::ScrollProbe {
namespace {

constexpr auto kFirstPort = 7311;
constexpr auto kPortsCount = 5;
constexpr auto kRecordsLimit = 1 << 17;
constexpr auto kStacksLimit = 1 << 12;
constexpr auto kReadChunk = 256;
constexpr auto kRecordsPerResponse = 20000;
constexpr auto kStacksPerResponse = 500;
constexpr auto kUpdatesLimit = 1 << 14;
constexpr auto kTraceUpdatesEvery = int64(1000000);
constexpr auto kTraceUpdatesFor = int64(100000);
constexpr auto kMinVBlankInterval = int64(1000);
constexpr auto kLongEvent = int64(200);
constexpr auto kLongPaint = int64(100);
constexpr auto kLongIteration = int64(4000);
constexpr auto kStuckAfter = int64(6000);
constexpr auto kScrollActiveFor = int64(1000000);
constexpr auto kStackFrames = 48;
constexpr auto kUpdateStackFrames = 24;
constexpr auto kStackCopyLimit = std::size_t(256 * 1024);
constexpr auto kRequestSizeLimit = 8192;

struct Record {
	char kind = 0;
	int type = 0;
	const std::type_info *name = nullptr;
	quintptr window = 0;
	int64 started = 0;
	int64 duration = 0;
	uint64 cycles = 0;
	std::array<int64, 3> values = {};
};

struct Stack {
	int64 stuckSince = 0;
	int64 taken = 0;
	int count = 0;
	std::array<DWORD64, kStackFrames> frames = {};
};

template <typename Type, int Limit>
class Ring final {
public:
	Ring() : _list(Limit) {
	}

	void push(const Type &value) {
		const auto lock = std::lock_guard(_mutex);
		_list[_written++ % Limit] = value;
	}

	[[nodiscard]] uint64 read(
			uint64 since,
			int limit,
			std::vector<Type> &to) {
		while (true) {
			const auto lock = std::lock_guard(_mutex);
			const auto oldest = (_written > Limit) ? (_written - Limit) : 0;
			since = std::clamp(since, oldest, _written);
			const auto count = std::min({
				_written - since,
				uint64(limit) - to.size(),
				uint64(kReadChunk) });
			if (!count) {
				return since;
			}
			for (auto i = uint64(0); i != count; ++i) {
				to.push_back(_list[since++ % Limit]);
			}
		}
	}

private:
	std::mutex _mutex;
	std::vector<Type> _list;
	uint64 _written = 0;

};

struct State {
	Ring<Record, kRecordsLimit> records;
	Ring<Stack, kStacksLimit> stacks;
	Ring<Stack, kUpdatesLimit> updates;

	Scope *current = nullptr;
	int64 iterationStarted = 0;
	int64 iterationEvents = 0;
	int64 blockedSince = 0;
	int64 idle = 0;
	int64 frameStarted = 0;

	std::atomic<int64> busySince = 0;
	std::atomic<int64> lastScroll = -kScrollActiveFor;
	std::atomic<bool> stopping = false;

	HANDLE mainThread = nullptr;
	DWORD64 stackBase = 0;
	uint64 startedCycles = 0;
	int64 started = 0;

	std::thread sampler;
	std::thread server;
	std::thread vblanks;
	PVOID traceHandler = nullptr;
	QMetaObject::Connection aboutToBlock;
	QMetaObject::Connection awake;
};

State *Instance = nullptr;

[[nodiscard]] int64 ToMicroseconds(int64 counter) {
	static const auto Frequency = [] {
		auto result = LARGE_INTEGER();
		QueryPerformanceFrequency(&result);
		return int64(result.QuadPart);
	}();
	return (counter / Frequency) * 1000000
		+ (counter % Frequency) * 1000000 / Frequency;
}

[[nodiscard]] int64 Now() {
	auto result = LARGE_INTEGER();
	QueryPerformanceCounter(&result);
	return ToMicroseconds(result.QuadPart);
}

[[nodiscard]] uint64 ThreadCycles() {
	auto result = ULONG64();
	return QueryThreadCycleTime(GetCurrentThread(), &result) ? result : 0;
}

[[nodiscard]] bool IsScrolledContent(QObject *receiver) {
	const auto parent = receiver->parent();
	if (!parent) {
		return false;
	} else if (dynamic_cast<Ui::ElasticScroll*>(parent)) {
		return true;
	}
	const auto area = dynamic_cast<QAbstractScrollArea*>(parent->parent());
	return area && (area->viewport() == parent);
}

void FinishIteration(int64 now) {
	const auto state = Instance;
	const auto started = std::exchange(state->iterationStarted, 0);
	const auto events = std::exchange(state->iterationEvents, 0);
	if (started && now - started >= kLongIteration) {
		state->records.push({
			.kind = 'L',
			.started = started,
			.duration = now - started,
			.values = { events },
		});
	}
}

void AboutToBlock() {
	const auto now = Now();
	FinishIteration(now);
	Instance->blockedSince = now;
	Instance->busySince = 0;
}

void Awake() {
	const auto now = Now();
	if (const auto since = std::exchange(Instance->blockedSince, 0)) {
		Instance->idle += now - since;
	}
	FinishIteration(now);
	Instance->iterationStarted = now;
	Instance->busySince = now;
}

// WHY: nothing here may allocate or lock while the main thread is suspended,
// it could own the heap or the loader lock. So only its stack is copied, and
// the copy is unwound after the thread is resumed.
[[nodiscard]] bool CopyMainStack(
		HANDLE thread,
		DWORD64 base,
		char *copy,
		CONTEXT *context,
		DWORD64 *top) {
	if (SuspendThread(thread) == DWORD(-1)) {
		return false;
	}
	auto result = false;
	context->ContextFlags = CONTEXT_FULL;
	if (GetThreadContext(thread, context)) {
		*top = context->Rsp & ~DWORD64(15);
		if (*top < base && base - *top <= kStackCopyLimit) {
			memcpy(copy, reinterpret_cast<void*>(*top), base - *top);
			result = true;
		}
	}
	ResumeThread(thread);
	return result;
}

[[nodiscard]] int Unwind(
		CONTEXT *context,
		DWORD64 from,
		DWORD64 till,
		DWORD64 *frames,
		int limit) {
	auto count = 0;
	__try {
		while (count < limit && context->Rip) {
			frames[count++] = context->Rip;
			auto image = DWORD64();
			const auto function = RtlLookupFunctionEntry(
				context->Rip,
				&image,
				nullptr);
			if (function) {
				auto data = PVOID();
				auto establisher = DWORD64();
				RtlVirtualUnwind(
					UNW_FLAG_NHANDLER,
					image,
					context->Rip,
					function,
					context,
					&data,
					&establisher,
					nullptr);
			} else if (count == 1) {
				context->Rip = *reinterpret_cast<DWORD64*>(context->Rsp);
				context->Rsp += sizeof(DWORD64);
			} else {
				break;
			}
			if (context->Rsp < from
				|| context->Rsp + sizeof(DWORD64) > till) {
				break;
			}
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
	return count;
}

[[nodiscard]] int UnwindCopy(
		CONTEXT *context,
		DWORD64 top,
		DWORD64 base,
		char *copy,
		DWORD64 *frames) {
	const auto from = reinterpret_cast<DWORD64>(copy);
	const auto till = from + (base - top);
	const auto relocate = [&](DWORD64 &value) {
		if (value >= top && value < base) {
			value = value - top + from;
		}
	};
	for (auto i = from; i + sizeof(DWORD64) <= till; i += sizeof(DWORD64)) {
		relocate(*reinterpret_cast<DWORD64*>(i));
	}
	for (const auto value : {
		&context->Rsp, &context->Rbp, &context->Rbx, &context->Rsi,
		&context->Rdi, &context->R12, &context->R13, &context->R14,
		&context->R15 }) {
		relocate(*value);
	}
	return Unwind(context, from, till, frames, kStackFrames);
}

template <typename Argument>
[[nodiscard]] DWORD64 UpdateAddress() {
	const auto method = static_cast<void(QWidget::*)(Argument)>(
		&QWidget::update);
	auto result = DWORD64();
	memcpy(&result, &method, sizeof(result));
	return result;
}

[[nodiscard]] const std::array<DWORD64, 2> &UpdateAddresses() {
	static const auto Result = std::array<DWORD64, 2>{
		UpdateAddress<const QRect&>(),
		UpdateAddress<const QRegion&>(),
	};
	return Result;
}

LONG CALLBACK TraceUpdate(EXCEPTION_POINTERS *info) {
	const auto original = info->ContextRecord;
	if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP
		|| !ranges::contains(UpdateAddresses(), original->Rip)) {
		return EXCEPTION_CONTINUE_SEARCH;
	}
	original->EFlags |= 0x10000; // Resume Flag, or it hits here forever.
	const auto state = Instance;
	auto context = *original;
	auto stack = Stack{
		.stuckSince = state->frameStarted,
		.taken = Now(),
	};
	stack.count = Unwind(
		&context,
		context.Rsp,
		state->stackBase,
		stack.frames.data(),
		kUpdateStackFrames);
	state->updates.push(stack);
	return EXCEPTION_CONTINUE_EXECUTION;
}

void TraceUpdates(HANDLE thread, bool enabled) {
	const auto addresses = UpdateAddresses();
	auto context = CONTEXT();
	context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
	if (SuspendThread(thread) == DWORD(-1)) {
		return;
	}
	if (GetThreadContext(thread, &context)) {
		context.Dr0 = enabled ? addresses[0] : 0;
		context.Dr1 = enabled ? addresses[1] : 0;
		context.Dr6 = 0;
		context.Dr7 = enabled ? 0x5 : 0;
		SetThreadContext(thread, &context);
	}
	ResumeThread(thread);
}

[[nodiscard]] Microsoft::WRL::ComPtr<IDXGIOutput> ActiveOutput() {
	const auto monitor = MonitorFromWindow(
		GetForegroundWindow(),
		MONITOR_DEFAULTTOPRIMARY);
	auto factory = Microsoft::WRL::ComPtr<IDXGIFactory1>();
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) {
		return {};
	}
	auto adapter = Microsoft::WRL::ComPtr<IDXGIAdapter1>();
	for (auto i = UINT(0)
		; SUCCEEDED(factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf()))
		; ++i) {
		auto output = Microsoft::WRL::ComPtr<IDXGIOutput>();
		for (auto j = UINT(0)
			; SUCCEEDED(adapter->EnumOutputs(j, output.ReleaseAndGetAddressOf()))
			; ++j) {
			auto description = DXGI_OUTPUT_DESC();
			if (SUCCEEDED(output->GetDesc(&description))
				&& description.Monitor == monitor) {
				return output;
			}
		}
	}
	return {};
}

void WatchVBlanks(not_null<State*> state) {
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
	auto output = Microsoft::WRL::ComPtr<IDXGIOutput>();
	auto last = int64();
	while (!state->stopping) {
		if (Now() - state->lastScroll > kScrollActiveFor) {
			output = nullptr;
			Sleep(20);
			continue;
		} else if (!output) {
			output = ActiveOutput();
		}
		if (!output || FAILED(output->WaitForVBlank())) {
			output = nullptr;
			Sleep(100);
			continue;
		}
		const auto now = Now();
		if (now - last < kMinVBlankInterval) {
			Sleep(1);
			continue;
		}
		last = now;
		state->records.push({ .kind = 'V', .started = now });
	}
}

void SampleStuckMain(not_null<State*> state) {
	auto tracing = false;
	const auto trace = [&](bool enabled) {
		if (tracing != enabled) {
			tracing = enabled;
			TraceUpdates(state->mainThread, enabled);
		}
	};
	const auto timer = CreateWaitableTimerExW(
		nullptr,
		nullptr,
		0x00000002, // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
		TIMER_ALL_ACCESS);
	const auto buffer = std::make_unique<char[]>(kStackCopyLimit + 16);
	const auto copy = reinterpret_cast<char*>(
		(reinterpret_cast<quintptr>(buffer.get()) + 15) & ~quintptr(15));
	while (!state->stopping) {
		if (Now() - state->lastScroll > kScrollActiveFor) {
			trace(false);
			Sleep(50);
			continue;
		}
		auto due = LARGE_INTEGER();
		due.QuadPart = -20000;
		if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
			WaitForSingleObject(timer, INFINITE);
		} else {
			Sleep(1);
		}
		const auto since = state->busySince.load();
		const auto now = Now();
		trace(now % kTraceUpdatesEvery < kTraceUpdatesFor);
		if (!since || now - since < kStuckAfter) {
			continue;
		}
		auto context = CONTEXT();
		auto top = DWORD64();
		auto stack = Stack{ .stuckSince = since, .taken = now };
		if (CopyMainStack(
				state->mainThread,
				state->stackBase,
				copy,
				&context,
				&top)) {
			stack.count = UnwindCopy(
				&context,
				top,
				state->stackBase,
				copy,
				stack.frames.data());
			state->stacks.push(stack);
		}
	}
	trace(false);
	if (timer) {
		CloseHandle(timer);
	}
}

[[nodiscard]] QByteArray SerializeMeta(not_null<State*> state, uint64 next) {
	const auto elapsed = std::max(Now() - state->started, int64(1));
	const auto cycles = __rdtsc() - state->startedCycles;
	return "{\"next\":" + QByteArray::number(qulonglong(next))
		+ ",\"pid\":" + QByteArray::number(qulonglong(GetCurrentProcessId()))
		+ ",\"now\":" + QByteArray::number(qlonglong(Now()))
		+ ",\"cyclesPerUs\":" + QByteArray::number(cycles / double(elapsed))
		+ "}\n";
}

[[nodiscard]] QByteArray SerializeRecords(
		not_null<State*> state,
		uint64 since) {
	auto list = std::vector<Record>();
	const auto next = state->records.read(since, kRecordsPerResponse, list);
	auto result = SerializeMeta(state, next);
	for (const auto &record : list) {
		result.append("[\"").append(record.kind).append("\",\"");
		result.append(record.name ? record.name->name() : "").append("\"");
		const auto add = [&](int64 value) {
			result.append(',').append(QByteArray::number(qlonglong(value)));
		};
		add(record.type);
		add(int64(record.window));
		add(record.started);
		add(record.duration);
		add(int64(record.cycles));
		for (const auto value : record.values) {
			add(value);
		}
		result.append("]\n");
	}
	return result;
}

[[nodiscard]] QByteArray SerializeStacks(
		not_null<State*> state,
		auto &ring,
		uint64 since) {
	auto list = std::vector<Stack>();
	const auto next = ring.read(since, kStacksPerResponse, list);
	auto result = SerializeMeta(state, next);
	for (const auto &stack : list) {
		result.append('[').append(
			QByteArray::number(qlonglong(stack.stuckSince)));
		result.append(',').append(QByteArray::number(qlonglong(stack.taken)));
		for (auto i = 0; i != stack.count; ++i) {
			const auto address = stack.frames[i];
			auto module = HMODULE();
			auto path = std::array<wchar_t, 1024>();
			GetModuleHandleExW(
				(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
					| GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT),
				reinterpret_cast<LPCWSTR>(address),
				&module);
			if (module) {
				GetModuleFileNameW(module, path.data(), DWORD(path.size() - 1));
			}
			result.append(",[\"").append(QDir::fromNativeSeparators(
				QString::fromWCharArray(path.data())).toUtf8());
			result.append("\",").append(QByteArray::number(
				qulonglong(address - reinterpret_cast<DWORD64>(module))));
			result.append(']');
		}
		result.append("]\n");
	}
	return result;
}

void HandleRequest(not_null<State*> state, not_null<QTcpSocket*> socket) {
	auto request = QByteArray();
	while (!request.contains("\r\n\r\n")) {
		if (request.size() > kRequestSizeLimit
			|| !socket->waitForReadyRead(1000)) {
			return;
		}
		request.append(socket->readAll());
	}
	const auto lines = request.split('\n');
	const auto first = lines.front().split(' ');
	const auto local = ranges::any_of(lines, [](const QByteArray &line) {
		const auto header = line.trimmed().toLower();
		return header.startsWith("host: 127.0.0.1:")
			|| header.startsWith("host: localhost:");
	});
	auto status = QByteArray("404 Not Found");
	auto body = QByteArray();
	if (local && first.size() > 1 && first[0] == "GET") {
		const auto url = QUrl(QString::fromLatin1(first[1]));
		const auto since = QUrlQuery(url).queryItemValue(
			u"since"_q).toULongLong();
		if (url.path() == u"/records"_q) {
			status = "200 OK";
			body = SerializeRecords(state, since);
		} else if (url.path() == u"/stacks"_q) {
			status = "200 OK";
			body = SerializeStacks(state, state->stacks, since);
		} else if (url.path() == u"/updates"_q) {
			status = "200 OK";
			body = SerializeStacks(state, state->updates, since);
		}
	}
	const QByteArray response = "HTTP/1.1 " + status
		+ "\r\nContent-Type: application/x-ndjson\r\nContent-Length: "
		+ QByteArray::number(body.size())
		+ "\r\nConnection: close\r\n\r\n"
		+ body;
	socket->write(response);
	while (socket->bytesToWrite() && socket->waitForBytesWritten(5000)) {
	}
	socket->disconnectFromHost();
}

void Serve(not_null<State*> state) {
	auto server = QTcpServer();
	server.setProxy(QNetworkProxy::NoProxy);
	for (auto i = 0; i != kPortsCount; ++i) {
		if (server.listen(QHostAddress::LocalHost, kFirstPort + i)) {
			break;
		}
	}
	while (server.isListening() && !state->stopping) {
		if (server.waitForNewConnection(200)) {
			const auto socket = std::unique_ptr<QTcpSocket>(
				server.nextPendingConnection());
			if (socket) {
				HandleRequest(state, socket.get());
			}
		}
	}
}

} // namespace

void Start() {
	const auto dispatcher = QAbstractEventDispatcher::instance();
	auto thread = HANDLE();
	if (Instance
		|| !dispatcher
		|| !DuplicateHandle(
			GetCurrentProcess(),
			GetCurrentThread(),
			GetCurrentProcess(),
			&thread,
			THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT,
			FALSE,
			0)) {
		return;
	}
	const auto state = Instance = new State();
	state->mainThread = thread;
	state->stackBase = reinterpret_cast<DWORD64>(
		reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
	state->started = Now();
	state->startedCycles = __rdtsc();
	state->aboutToBlock = QObject::connect(
		dispatcher,
		&QAbstractEventDispatcher::aboutToBlock,
		AboutToBlock);
	state->awake = QObject::connect(
		dispatcher,
		&QAbstractEventDispatcher::awake,
		Awake);
	state->traceHandler = AddVectoredExceptionHandler(1, TraceUpdate);
	state->vblanks = std::thread([=] { WatchVBlanks(state); });
	state->sampler = std::thread([=] { SampleStuckMain(state); });
	state->server = std::thread([=] { Serve(state); });
}

void Stop() {
	const auto state = Instance;
	if (!state) {
		return;
	}
	QObject::disconnect(state->aboutToBlock);
	QObject::disconnect(state->awake);
	state->stopping = true;
	state->sampler.join();
	state->server.join();
	state->vblanks.join();
	RemoveVectoredExceptionHandler(state->traceHandler);
	CloseHandle(state->mainThread);
	Instance = nullptr;
	delete state;
}

Scope::Scope(QObject *receiver, QEvent *e) {
	const auto state = Instance;
	if (!state || !receiver) {
		return;
	}
	_active = true;
	_parent = std::exchange(state->current, this);
	_type = e->type();
	_class = &typeid(*receiver);
	_started = Now();
	if (!_parent) {
		_cycles = ThreadCycles();
		state->busySince = _started;
	}
	const auto widget = receiver->isWidgetType()
		? static_cast<QWidget*>(receiver)
		: nullptr;
	if (_type == QEvent::UpdateRequest) {
		// Paced by the vblank they come to the window, not to its widget.
		_window = receiver->isWindowType()
			? reinterpret_cast<quintptr>(QWidget::find(
				static_cast<QWindow*>(receiver)->winId()))
			: reinterpret_cast<quintptr>(receiver);
		state->frameStarted = _started;
	} else if (_type == QEvent::Move && widget) {
		const auto move = static_cast<QMoveEvent*>(e);
		const auto delta = move->pos().y() - move->oldPos().y();
		if (delta && IsScrolledContent(receiver)) {
			state->lastScroll = _started;
			state->records.push({
				.kind = 'M',
				.name = _class,
				.window = reinterpret_cast<quintptr>(widget->window()),
				.started = _started,
				.values = { delta, move->pos().y() },
			});
		}
	} else if (_type == QEvent::Wheel
		&& widget
		&& (!_parent || _parent->_type != QEvent::Wheel || !_parent->_window)) {
		const auto wheel = static_cast<QWheelEvent*>(e);
		_window = reinterpret_cast<quintptr>(widget->window());
		state->lastScroll = _started;
		state->records.push({
			.kind = 'W',
			.name = _class,
			.window = _window,
			.started = _started,
			.values = {
				wheel->angleDelta().y(),
				wheel->pixelDelta().y(),
				int64(wheel->phase()),
			},
		});
	}
}

Scope::~Scope() {
	if (!_active) {
		return;
	}
	const auto state = Instance;
	const auto now = Now();
	const auto duration = now - _started;
	const auto cycles = _parent ? 0 : (ThreadCycles() - _cycles);
	state->current = _parent;
	if (!_parent) {
		state->iterationEvents += duration;
		if (state->busySince) {
			state->busySince = now;
		}
	}
	auto record = Record{
		.type = int(_type),
		.name = _class,
		.window = _window,
		.started = _started,
		.duration = duration,
		.cycles = cycles,
	};
	if (_type == QEvent::Paint) {
		auto outer = _parent;
		while (outer
			&& outer->_type != QEvent::Paint
			&& outer->_type != QEvent::UpdateRequest) {
			outer = outer->_parent;
		}
		if (outer) {
			outer->_paintTime += duration;
			++outer->_paints;
		}
		const auto self = duration - _paintTime;
		if (!outer || self >= kLongPaint) {
			record.kind = outer ? 'P' : 'R';
			record.values = { self };
			state->records.push(record);
		}
	} else if (_type == QEvent::UpdateRequest) {
		state->frameStarted = 0;
		record.kind = 'F';
		record.values = { _paintTime, _paints, state->idle };
		state->records.push(record);
	} else if (_type == QEvent::Timer
		&& *_class == typeid(Ui::Animations::Manager)) {
		record.kind = 'T';
		state->records.push(record);
	} else if (!_parent && duration >= kLongEvent) {
		record.kind = 'E';
		state->records.push(record);
	}
}

} // namespace AyuFeatures::ScrollProbe
