#pragma once

#include "LibraryFiles.h"

#include <QRegularExpression>
#include <QString>

namespace rt {

// Only pass the file name here. Drive letters and directory separators
// belong to the selected folder, never to a sequence title.
inline QString exportFileName(QString name)
{
    static const QRegularExpression invalid(QStringLiteral("[\\x00-\\x1f<>:\"/\\\\|?*]"));
    name = name.trimmed();
    name.replace(QStringLiteral(": "), QStringLiteral(" - "));
    name.replace(invalid, QStringLiteral("_"));
    while (name.endsWith('.') || name.endsWith(' ')) name.chop(1);
    if (name.isEmpty()) return QStringLiteral("export");
    if (!library::validLeaf(name)) name.prepend('_'); // Reserved device names, e.g. CON
    return name;
}

} // namespace rt
