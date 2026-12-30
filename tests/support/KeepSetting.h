#pragma once

#include <QSettings>
#include <QString>
#include <QVariant>

#include <utility>

namespace rt::test {

/// Puts one of the app's saved settings back at the end of a test, also of one
/// that fails: the store is the one of the person running the tests.
class KeepSetting
{
public:
    explicit KeepSetting(QString key) : m_key(std::move(key)), m_value(m_store.value(m_key)) {}
    ~KeepSetting()
    {
        if (m_value.isValid()) m_store.setValue(m_key, m_value);
        else                   m_store.remove(m_key);
    }
    KeepSetting(const KeepSetting&) = delete;
    KeepSetting& operator=(const KeepSetting&) = delete;

private:
    QSettings m_store{QStringLiteral("RoundtableMedia"), QStringLiteral("RoundtableNLE")};
    QString   m_key;
    QVariant  m_value;
};

} // namespace rt::test
