#pragma once

#include <QMetaObject>
#include <QObject>

#include <mutex>
#include <utility>

namespace Fooyin::Bandcamp {
class BandcampWorkerDelivery
{
public:
    explicit BandcampWorkerDelivery(QObject* receiver)
        : m_receiver{receiver}
    { }

    template <typename Callback>
    void post(Callback&& callback)
    {
        const std::lock_guard lock{m_mutex};
        if(m_receiver) {
            QMetaObject::invokeMethod(m_receiver, std::forward<Callback>(callback), Qt::QueuedConnection);
        }
    }

    void stop()
    {
        const std::lock_guard lock{m_mutex};
        m_receiver = nullptr;
    }

private:
    std::mutex m_mutex;
    QObject* m_receiver;
};
} // namespace Fooyin::Bandcamp
