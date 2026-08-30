#ifndef QDEBUG_STUB_H
#define QDEBUG_STUB_H

#include <cstddef>

struct QDebugStub {
    template <typename T>
    QDebugStub &operator<<(const T &) { return *this; }
    QDebugStub &operator<<(const char *) { return *this; }
    QDebugStub &operator<<(const void *) { return *this; }
};

inline QDebugStub qDebug() { return QDebugStub(); }

#endif
