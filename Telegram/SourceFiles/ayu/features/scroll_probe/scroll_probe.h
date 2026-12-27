// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#pragma once

#include <typeinfo>

namespace AyuFeatures::ScrollProbe {

void Start();
void Stop();

class Scope final {
public:
	Scope(QObject *receiver, QEvent *e);
	Scope(const Scope &other) = delete;
	Scope &operator=(const Scope &other) = delete;
	~Scope();

private:
	Scope *_parent = nullptr;
	const std::type_info *_class = nullptr;
	QEvent::Type _type = QEvent::None;
	quintptr _window = 0;
	int64 _started = 0;
	uint64 _cycles = 0;
	int64 _paintTime = 0;
	int _paints = 0;
	bool _active = false;

};

} // namespace AyuFeatures::ScrollProbe
