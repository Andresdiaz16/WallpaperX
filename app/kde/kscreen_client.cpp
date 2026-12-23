// SPDX-License-Identifier: GPL-3.0-or-later

#include "kscreen_client.h"

#include <QHash>

#include <algorithm>
#include <tuple>
#include <utility>

namespace wallpaperx {

namespace {

// A model name read from an EDID is kept for the same output only while the same panel is
// attached, so a re-read does not fall back to connector names until the source names it again.
void keepKnownNames(QList<Monitor>& fresh, const QList<Monitor>& known)
{
    for (Monitor& monitor : fresh) {
        const auto was = std::ranges::find(known, monitor.outputName, &Monitor::outputName);
        if (was != known.end() && !monitor.panel.isEmpty() && was->panel == monitor.panel) {
            monitor.displayName = was->displayName;
        }
    }
}

// The screen the app chooses while the user has chosen none: the primary, else the first listed; null for none selectable.
const Monitor* firstChoice(const QList<Monitor>& monitors)
{
    const Monitor* first = nullptr;
    for (const Monitor& monitor : monitors) {
        if (monitor.selectable() && (first == nullptr || (monitor.primary && !first->primary))) {
            first = &monitor;
        }
    }
    return first;
}

} // namespace

KScreenClient::KScreenClient(std::unique_ptr<KScreenSource> source, QObject* parent)
    : QObject(parent)
    , m_source(source.release())
{
    Q_ASSERT(m_source != nullptr);
    m_source->setParent(this);
    connect(m_source, &KScreenSource::loading, this, [this] { settle(State::Loading, {}); });
    connect(m_source, &KScreenSource::unavailable, this, [this](const QString& reason) { settle(State::Unavailable, reason); });
    connect(m_source, &KScreenSource::answered, this, &KScreenClient::settleReady);
    connect(m_source, &KScreenSource::named, this, &KScreenClient::rename);
    connect(m_source, &KScreenSource::changed, this, &KScreenClient::refresh);
    // Only an Unavailable client has no read running; any other will read what came back.
    connect(m_source, &KScreenSource::returned, this, [this] {
        if (m_state == State::Unavailable) {
            refresh();
        }
    });
}

QVariantMap KScreenClient::screenNames() const
{
    const QList<Monitor> listed = monitors();
    QVariantMap names;
    QHash<QString, QList<const Monitor*>> byModel;
    for (const Monitor& monitor : listed) {
        names.insert(monitor.outputName, monitor.displayName);
        if (monitor.displayName != monitor.outputName) {
            byModel[monitor.displayName].append(&monitor);
        }
    }
    for (QList<const Monitor*>& twins : byModel) {
        if (twins.size() < 2) {
            continue;
        }
        std::ranges::sort(twins, [](const Monitor* a, const Monitor* b) {
            return std::tuple(a->geometry.x(), a->geometry.y(), a->outputName) <
                   std::tuple(b->geometry.x(), b->geometry.y(), b->outputName);
        });
        for (qsizetype i = 0; i < twins.size(); ++i) {
            // One pass, so a "%2" in a model name is not filled too.
            names.insert(twins[i]->outputName, tr("%1 (%2)").arg(twins[i]->displayName, QString::number(i + 1)));
        }
    }
    return names;
}

QString KScreenClient::screenName(const QString& outputName) const
{
    return screenNames().value(outputName, outputName).toString();
}

Monitor KScreenClient::selectedMonitor() const
{
    if (m_state != State::Ready) {
        return {};
    }
    const auto it = std::ranges::find(m_answer, m_selection, &Monitor::outputName);
    return (it == m_answer.end() || !it->selectable()) ? Monitor{} : *it;
}

void KScreenClient::refresh()
{
    if (m_state == State::Unavailable) {
        settle(State::Loading, {});
    }
    m_source->read();
}

void KScreenClient::settle(State state, QString reason)
{
    Q_ASSERT(state != State::Ready);
    const Shown before = shown();
    m_state = state;
    m_unavailableReason = std::move(reason);
    settled(before);
}

void KScreenClient::settleReady(QList<Monitor> answer)
{
    const Shown before = shown();
    keepKnownNames(answer, m_answer);
    m_state = State::Ready;
    m_unavailableReason.clear();
    m_answer = std::move(answer);
    settled(before);
    ask(std::exchange(m_asked, {}));
}

void KScreenClient::rename(int kscreenId, const QString& modelName)
{
    const auto it = std::ranges::find(m_answer, kscreenId, &Monitor::kscreenId);
    if (it == m_answer.end()) {
        return;
    }
    const QString& shown = modelName.isEmpty() ? it->outputName : modelName;
    if (it->displayName == shown) {
        return;
    }
    it->displayName = shown;
    emit monitorsChanged();
    if (it->outputName == selectedOutput()) {
        emit selectionChanged();
    }
}

void KScreenClient::settled(const Shown& before)
{
    // Only an answer can say a monitor is gone: Loading and Unavailable carry no list, and the
    // accessors hide a remembered choice until a Ready answer lists it again.
    if (m_state == State::Ready && selectedOutput().isEmpty()) {
        const Monitor* first = m_userChose ? nullptr : firstChoice(m_answer);
        m_selection = first != nullptr ? first->outputName : QString();
    }

    // Emitted after every field is written, so no handler sees a state paired with the
    // previous answer's monitors.
    if (m_state != before.state || m_unavailableReason != before.reason) {
        emit stateChanged();
    }
    if (monitors() != before.monitors) {
        emit monitorsChanged();
    }
    if (selectedMonitor() != before.selection) {
        emit selectionChanged();
    }
}

bool KScreenClient::select(const QString& outputName)
{
    const QList<Monitor> shownMonitors = monitors();
    const auto it = std::ranges::find(shownMonitors, outputName, &Monitor::outputName);
    if (it == shownMonitors.end() || !it->selectable()) {
        return false;
    }
    // Picking the one the app chose makes it the user's too.
    m_userChose = true;
    if (selectedOutput() != outputName) {
        m_selection = outputName;
        emit selectionChanged();
    }
    return true;
}

void KScreenClient::ask(const QString& outputName)
{
    if (outputName.isEmpty()) {
        return;
    }
    if (m_state != State::Ready) {
        m_asked = outputName;
    } else if (select(outputName)) {
        emit askedFor();
    }
}

} // namespace wallpaperx
