#include "bandcamptrackuri.h"

namespace Fooyin::Bandcamp {
namespace {
constexpr char UriPrefix[]          = "bandcamp://track/";
constexpr qsizetype UriPrefixLength = sizeof(UriPrefix) - 1;
} // namespace

QString bandcampTrackUri(qint64 trackId)
{
    if(trackId <= 0) {
        return {};
    }

    return QString::fromLatin1(UriPrefix) + QString::number(trackId);
}

std::optional<qint64> parseBandcampTrackUri(const QString& uri)
{
    if(uri.size() <= UriPrefixLength || !uri.startsWith(QLatin1StringView{UriPrefix})) {
        return std::nullopt;
    }

    const QStringView digits{uri.constData() + UriPrefixLength, uri.size() - UriPrefixLength};
    bool ok       = false;
    const auto id = digits.toLongLong(&ok);
    if(!ok || id <= 0) {
        return std::nullopt;
    }

    return id;
}
} // namespace Fooyin::Bandcamp
