// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ApiActions.h"

#include <QHash>
#include <QPair>
#include <optional>

// 音源回调只携带 action 和 source。同一音源的同类搜索必须串行，
// 不同类别或音源可以并行，旧查询完成时丢弃它的结果。
class SearchRequests
{
public:
    struct Request {
        QString action;
        QVariantMap args;
        int source;
        quint64 generation;
    };

    struct Completion {
        bool current;
        std::optional<Request> followUp;
    };

    void invalidate()
    {
        ++m_generation;
        m_query.reset();
    }

    std::optional<Request> submit(const QString &action, const QVariantMap &args, int source)
    {
        const int page = args.value(ApiArg::Page, 1).toInt();
        if (page <= 1) {
            invalidate();
            m_query = Request{action, args, source, m_generation};
        } else if (!m_query || m_query->action != action || m_query->source != source
                   || m_query->args.value(ApiArg::Keyword) != args.value(ApiArg::Keyword)
                   || m_query->args.value(ApiArg::Type) != args.value(ApiArg::Type)) {
            return {};
        }

        Request request{action, args, source, m_generation};
        const QPair<QString, int> key{action, source};
        if (auto it = m_channels.find(key); it != m_channels.end()) {
            if (it->running.generation == m_generation
                && it->running.args.value(ApiArg::Page) == args.value(ApiArg::Page))
                return {};
            it->waiting = request;
            return {};
        }
        m_channels.insert(key, Channel{request, {}});
        return request;
    }

    std::optional<Completion> complete(const QString &action, int source)
    {
        const auto it = m_channels.find({action, source});
        if (it == m_channels.end())
            return {};
        const bool current = it->running.generation == m_generation;
        if (it->waiting && it->waiting->generation == m_generation) {
            Request next = *it->waiting;
            it->running = next;
            it->waiting.reset();
            return Completion{current, next};
        }
        m_channels.erase(it);
        return Completion{current, {}};
    }

private:
    struct Channel {
        Request running;
        std::optional<Request> waiting;
    };

    quint64 m_generation = 0;
    std::optional<Request> m_query;
    QHash<QPair<QString, int>, Channel> m_channels;
};
