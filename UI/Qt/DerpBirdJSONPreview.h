#pragma once

#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QVector>
#include <algorithm>

namespace Ladybird {

// Preorder indices let a closed branch skip its whole subtree. Only a window of
// visible rows crosses the WebUI bridge, even when a search opens every branch.
class DerpBirdJSONPreview {
public:
    explicit DerpBirdJSONPreview(JsonValue const& root) { append(root, "$", -1, 0); }

    explicit DerpBirdJSONPreview(QString body)
        : m_raw(std::move(body))
    {
    }

    QJsonObject page(QString const& query, bool sensitive, int match, int start, int count, int toggle, bool locate)
    {
        if (!m_ready || query != m_query || sensitive != m_sensitive || (locate && m_manual_change && !query.isEmpty())) {
            m_manual_change = false;
            m_query = query;
            m_sensitive = sensitive;
            m_matches.clear();
            if (!m_raw.isNull()) build_text_rows(query, sensitive);
            if (!query.isEmpty()) {
                auto cs = sensitive ? Qt::CaseSensitive : Qt::CaseInsensitive;
                int opened_through = 0;
                QSet<int> parents;
                for (int id = 0; id < m_rows.size(); ++id) {
                    auto const& row = m_rows[id];
                    if (!row.key.contains(query, cs) && !row.value.contains(query, cs)
                        && !(query.contains(':') && (row.key + ": " + row.value).contains(query, cs))) continue;
                    m_matches.append(id);
                    for (int p = row.parent; p >= 0 && !parents.contains(p); p = m_rows[p].parent) {
                        parents.insert(p);
                        m_rows[p].expanded = true;
                    }
                    for (int i = qMax(id, opened_through); i < row.end; ++i)
                        m_rows[i].expanded = m_rows[i].branch;
                    opened_through = qMax(opened_through, row.end);
                }
            }
            m_ready = false;
        }
        if (toggle >= 0 && toggle < m_rows.size() && m_rows[toggle].branch) {
            m_rows[toggle].expanded = !m_rows[toggle].expanded;
            m_manual_change = true;
            m_ready = false;
        }
        if (!m_ready) {
            m_visible.clear();
            for (int id = 0; id < m_rows.size();) {
                m_visible.append(id);
                auto const& row = m_rows[id];
                id = row.branch && !row.expanded ? row.end : id + 1;
            }
            m_ready = true;
        }
        int total = m_matches.size();
        int index = total ? ((match % total) + total) % total : 0;
        int active = total ? m_matches[index] : -1;
        int position = -1;
        if (locate && active >= 0) {
            position = std::lower_bound(m_visible.cbegin(), m_visible.cend(), active) - m_visible.cbegin();
            start = qMax(0, position - 8);
        }
        start = qBound(0, start, int(m_visible.size()));
        QJsonArray rows;
        int end = qMin(start + qBound(1, count, 1024), int(m_visible.size()));
        for (int i = start; i < end; ++i) {
            int id = m_visible[i];
            auto const& row = m_rows[id];
            rows.append(QJsonObject { {"id", id}, {"depth", row.depth}, {"key", excerpt(row.key)}, {"value", excerpt(row.value)},
                {"branch", row.branch}, {"expanded", row.expanded} });
        }
        return { {"rows", rows}, {"start", start}, {"length", int(m_visible.size())}, {"matches", total},
            {"match", index}, {"active", active}, {"position", position} };
    }

private:
    // Keep a single long scalar from turning a visible window into a full-body
    // transfer. The Response tab exposes the complete text in bounded rows.
    QString excerpt(QString const& text) const
    {
        constexpr int limit = 2048;
        if (text.size() <= limit) return text;
        auto hit = m_query.isEmpty() ? 0 : text.indexOf(m_query, 0, m_sensitive ? Qt::CaseSensitive : Qt::CaseInsensitive);
        auto start = qMax<qsizetype>(0, hit - 64);
        return (start ? QStringLiteral("…") : QString()) + text.mid(start, limit)
            + (start + limit < text.size() ? QStringLiteral("…") : QString());
    }
    void build_text_rows(QString const& query, bool sensitive)
    {
        m_rows.clear();
        qsizetype start = 0;
        int line = 1;
        auto cs = sensitive ? Qt::CaseSensitive : Qt::CaseInsensitive;
        qsizetype newline = m_raw.indexOf('\n');
        for (;;) {
            auto line_end = newline < 0 ? m_raw.size() : newline;
            auto end = qMin(start + 2048, line_end);
            if (end < line_end) {
                if (m_raw.at(end - 1).isHighSurrogate()) --end;
                // Keep a hit straddling a display row in one piece.
                if (query.size() > 1) {
                    auto from = qMax(start, end - query.size() + 1);
                    auto hit = QStringView(m_raw).mid(from, qMin(line_end - from, end - from + query.size() - 1)).indexOf(query, 0, cs);
                    if (hit >= 0 && from + hit < end && from + hit + query.size() > end)
                        end = from + hit == start ? start + query.size() : from + hit;
                }
            }
            m_rows.append({QString::number(line), m_raw.mid(start, end - start), -1, 0, int(m_rows.size() + 1), false, false});
            if (end == line_end) {
                if (newline < 0) break;
                start = end + 1;
                newline = m_raw.indexOf('\n', start);
                ++line;
            } else start = end;
        }
    }
    QString m_raw;
    struct Row { QString key, value; int parent, depth, end; bool branch, expanded; };
    void append(JsonValue const& value, QString key, int parent, int depth)
    {
        int id = m_rows.size();
        bool branch = value.is_array() || value.is_object();
        m_rows.append({ std::move(key), {}, parent, depth, id + 1, branch, id < 4 });
        if (value.is_array()) {
            auto const& array = value.as_array();
            m_rows[id].value = QString("Array(%1)").arg(array.size());
            int i = 0;
            for (auto const& child : array.values()) append(child, QString::number(i++), id, depth + 1);
        } else if (value.is_object()) {
            auto const& object = value.as_object();
            m_rows[id].value = QString("{%1}").arg(object.size());
            object.for_each_member([&](auto const& name, auto const& child) {
                append(child, QString::fromUtf8(name.bytes_as_string_view().characters_without_null_termination(), name.bytes().size()), id, depth + 1);
            });
        } else {
            auto text = value.serialized();
            m_rows[id].value = QString::fromUtf8(text.bytes_as_string_view().characters_without_null_termination(), text.bytes().size());
        }
        m_rows[id].end = m_rows.size();
    }
    QVector<Row> m_rows;
    QVector<int> m_visible, m_matches;
    QString m_query;
    bool m_sensitive { false }, m_ready { false }, m_manual_change { false };
};

}
