#include "CalendarStore.h"
#include <QThread>
#include "Atomic.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QFileSystemWatcher>
#include <QtCore/QTimer>
#include <QtCore/QTextStream>
#include <QtCore/QUuid>
#include <QtCore/QRegularExpression>

#include <libical/ical.h>

#include <functional>
#include <map>
#include <algorithm>

namespace {

QString homePath()        { return QDir::homePath(); }
QString khalConfigPath()  { return homePath() + QStringLiteral("/.config/khal/config"); }
QString defaultStorageRoot() { return homePath() + QStringLiteral("/.local/share/khal/calendars"); }

QString cleanIniValue(QString v) {
    v = v.trimmed();
    if (v.size() >= 2 && v.startsWith(QLatin1Char('"')) && v.endsWith(QLatin1Char('"')))
        v = v.mid(1, v.size() - 2);
    if (v.size() >= 2 && v.startsWith(QLatin1Char('\'')) && v.endsWith(QLatin1Char('\'')))
        v = v.mid(1, v.size() - 2);
    return v;
}

QString expandTilde(QString p) {
    if (p.startsWith(QStringLiteral("~/"))) return homePath() + p.mid(1);
    return p;
}

// Recursively scan for *.ics files. Tracks visited canonical paths to
// guard against symlink loops.
void scanIcsRecursive(const QString& dir, QStringList& out, QSet<QString>& seen) {
    if (QThread::currentThread()->isInterruptionRequested()) return;
    const QFileInfo here(dir);
    if (!here.exists()) return;
    const QString canonical = here.canonicalFilePath();
    if (canonical.isEmpty() || seen.contains(canonical)) return;
    seen.insert(canonical);

    const QDir d(dir);
    const auto entries = d.entryInfoList(
        QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo& fi : entries) {
        if (fi.isDir())
            scanIcsRecursive(fi.absoluteFilePath(), out, seen);
        else if (fi.isFile() && fi.suffix().compare(QLatin1String("ics"), Qt::CaseInsensitive) == 0)
            out << fi.absoluteFilePath();
    }
}

// Drop CATEGORIES properties from a VEVENT (call before adding new ones).
void clearCategories(icalcomponent* vevent) {
    icalproperty* p = icalcomponent_get_first_property(vevent, ICAL_CATEGORIES_PROPERTY);
    while (p) {
        icalproperty* next = icalcomponent_get_next_property(vevent, ICAL_CATEGORIES_PROPERTY);
        icalcomponent_remove_property(vevent, p);
        icalproperty_free(p);
        p = next;
    }
}

void clearRrule(icalcomponent* vevent) {
    icalproperty* p = icalcomponent_get_first_property(vevent, ICAL_RRULE_PROPERTY);
    while (p) {
        icalproperty* next = icalcomponent_get_next_property(vevent, ICAL_RRULE_PROPERTY);
        icalcomponent_remove_property(vevent, p);
        icalproperty_free(p);
        p = next;
    }
}

// Locate the override VEVENT (UID + RECURRENCE-ID) inside a parsed VCALENDAR.
// Compare occurrence instants after resolving the property timezone.
icalcomponent* findOverrideVevent(icalcomponent* root, const QString& uid,
                                  const QDateTime& recurrenceId) {
    for (icalcomponent* ve = icalcomponent_get_first_component(root, ICAL_VEVENT_COMPONENT);
         ve; ve = icalcomponent_get_next_component(root, ICAL_VEVENT_COMPONENT)) {
        icalproperty* rid = icalcomponent_get_first_property(ve, ICAL_RECURRENCEID_PROPERTY);
        if (!rid) continue;
        if (QString::fromUtf8(icalcomponent_get_uid(ve)) != uid) continue;
        icaltimetype t = icalproperty_get_recurrenceid(rid);
        if (auto* zone = icalproperty_get_first_parameter(rid, ICAL_TZID_PARAMETER))
            t.zone = IcalParser::resolveTimezone(QString::fromUtf8(icalparameter_get_tzid(zone)), root);
        const QDateTime dt = IcalParser::icalTimeToQDateTime(t);
        if (dt == recurrenceId)
            return ve;
    }
    return nullptr;
}

// Locate the master VEVENT (UID match, no RECURRENCE-ID) inside a parsed VCALENDAR.
icalcomponent* findMasterVevent(icalcomponent* root, const QString& uid) {
    for (icalcomponent* ve = icalcomponent_get_first_component(root, ICAL_VEVENT_COMPONENT);
         ve; ve = icalcomponent_get_next_component(root, ICAL_VEVENT_COMPONENT)) {
        if (icalcomponent_get_first_property(ve, ICAL_RECURRENCEID_PROPERTY)) continue;
        if (QString::fromUtf8(icalcomponent_get_uid(ve)) == uid) return ve;
    }
    return nullptr;
}

QDateTime propertyDate(icalproperty* property, icaltimetype value, icalcomponent* root) {
    if (auto* zone = icalproperty_get_first_parameter(property, ICAL_TZID_PARAMETER))
        value.zone = IcalParser::resolveTimezone(QString::fromUtf8(icalparameter_get_tzid(zone)), root);
    return IcalParser::icalTimeToQDateTime(value);
}

void removeEvent(icalcomponent* root, icalcomponent* event) {
    icalcomponent_remove_component(root, event);
    icalcomponent_free(event);
}

bool addExdate(icalcomponent* root, icalcomponent* event, const Event& master,
               const QDateTime& occurrence) {
    for (auto* p = icalcomponent_get_first_property(event, ICAL_EXDATE_PROPERTY);
         p; p = icalcomponent_get_next_property(event, ICAL_EXDATE_PROPERTY)) {
        const auto existing = propertyDate(p, icalproperty_get_exdate(p), root);
        if (existing == occurrence || (master.allDay && existing.date() == occurrence.date()))
            return true;
    }
    auto* property = icalproperty_new_exdate(IcalParser::qDateTimeToIcalTime(occurrence, master.allDay));
    if (!property) return false;
    icalcomponent_add_property(event, property);
    return true;
}

struct CalendarChanges {
    struct File {
        QByteArray before;
        ical::ComponentPtr root;
    };

    std::map<QString, File> files;

    icalcomponent* load(const QString& path, QString* error) {
        const auto found = files.find(path);
        if (found != files.end()) return found->second.root.get();
        QFile input(path);
        if (!input.open(QIODevice::ReadOnly)) {
            if (error) *error = QStringLiteral("Cannot read ") + path;
            return nullptr;
        }
        auto bytes = input.readAll();
        auto root = IcalParser::parseToComponent(bytes);
        if (!root || input.error() != QFileDevice::NoError) {
            if (error) *error = QStringLiteral("Cannot parse ") + path;
            return nullptr;
        }
        return files.emplace(path, File{std::move(bytes), std::move(root)}).first->second.root.get();
    }

    bool commit(QString* error, const QString& newPath = {}, icalcomponent* newRoot = nullptr) const {
        std::vector<Atomic::FileChange> changes;
        if (newRoot) {
            const auto bytes = IcalParser::serializeComponent(newRoot).toUtf8();
            if (bytes.isEmpty() || newPath.isEmpty()) {
                if (error) *error = QStringLiteral("Cannot prepare the new calendar file");
                return false;
            }
            changes.push_back({newPath, std::nullopt, bytes});
        }
        for (const auto& [path, file] : files) {
            std::optional<QByteArray> after;
            auto* root = file.root.get();
            for (auto* child = icalcomponent_get_first_component(root, ICAL_ANY_COMPONENT);
                 child; child = icalcomponent_get_next_component(root, ICAL_ANY_COMPONENT)) {
                if (icalcomponent_isa(child) == ICAL_VTIMEZONE_COMPONENT) continue;
                after = IcalParser::serializeComponent(root).toUtf8();
                if (after->isEmpty()) {
                    if (error) *error = QStringLiteral("Cannot serialize ") + path;
                    return false;
                }
                break;
            }
            changes.push_back({path, file.before, std::move(after)});
        }
        return Atomic::applyChanges(changes, error);
    }
};

} // namespace

CalendarStore::CalendarStore(QObject* parent)
    : QObject(parent)
    , m_watcher(new QFileSystemWatcher(this))
    , m_debounce(new QTimer(this))
{
    m_debounce->setSingleShot(true);
    m_debounce->setInterval(200);
    connect(m_debounce, &QTimer::timeout, this, &CalendarStore::debouncedRescan);
    connect(m_watcher, &QFileSystemWatcher::directoryChanged,
            this, &CalendarStore::handleFsEvent);
    connect(m_watcher, &QFileSystemWatcher::fileChanged,
            this, &CalendarStore::handleFsEvent);
}

CalendarStore::~CalendarStore() = default;

// ── Slots ─────────────────────────────────────────────────────────────

void CalendarStore::rescanAll() {
    if (QThread::currentThread()->isInterruptionRequested()) return;
    m_calendars = discoverCalendars();
    m_calendarPaths.clear();
    for (const auto& c : m_calendars)
        m_calendarPaths.insert(c.name, c.path);

    m_events.clear();
    for (const auto& cal : m_calendars) {
        if (QThread::currentThread()->isInterruptionRequested()) return;
        // seenDirs is PER CALENDAR: a shared set attributed every event of
        // nested/duplicated khal paths to whichever calendar scanned first.
        QSet<QString> seenDirs;
        QStringList icsFiles;
        scanIcsRecursive(cal.path, icsFiles, seenDirs);
        for (const QString& path : icsFiles) {
            if (QThread::currentThread()->isInterruptionRequested()) return;
            auto parsed = IcalParser::parseFile(path, cal.name);
            for (auto& ev : parsed) m_events.push_back(std::move(ev));
        }
    }
    rebuildWatchPaths();
    emit storeRefreshed(calendarNamesInternal());
}

void CalendarStore::requestRange(QDate from, QDate to) {
    emit rangeReady(from, to, eventsInRange(from, to), eventsByDate(from, to));
}

void CalendarStore::requestDay(QDate date) {
    emit dayReady(date, eventsOnDate(date));
}

void CalendarStore::requestSearch(QString requestId, QString query, QDate from, QDate to) {
    if(!from.isValid() || !to.isValid() || from>to || from.daysTo(to)>365) {emit searchReady(requestId,{},false);return;}
    const auto terms=query.toCaseFolded().split(QRegularExpression(QStringLiteral("\\s+")),Qt::SkipEmptyParts);
    QVariantList matches;
    // Expansion stays on this serial libical worker; requests are bounded by
    // the facade to one year and replies to 100 occurrences.
    QSet<QString> matchingUids;
    for(const auto& event:m_events) {
        const auto text=(event.title+QLatin1Char(' ')+event.description+QLatin1Char(' ')+event.location+QLatin1Char(' ')+event.calendar).toCaseFolded();
        bool match=true;
        for(const auto& term:terms)if(!text.contains(term)){match=false;break;}
        if(match)matchingUids.insert(event.uid);
    }
    std::vector<Event> candidates;
    for(const auto& event:m_events)if(matchingUids.contains(event.uid))candidates.push_back(event);
    QSet<QString> seen;
    // Weekly chunks bound transient occurrence memory and allow stopping after
    // the first 101 matches instead of expanding an entire busy year.
    for(QDate begin=from;begin<=to;begin=begin.addDays(7)) {
        if(QThread::currentThread()->isInterruptionRequested())return;
        auto events=IcalParser::expandRange(candidates,begin,std::min(begin.addDays(6),to));
        std::stable_sort(events.begin(),events.end(),[](const QVariant& left,const QVariant& right){
            return left.toMap().value(QStringLiteral("start")).toDateTime()<right.toMap().value(QStringLiteral("start")).toDateTime();
        });
        for(const auto& value:events) {
            const auto event=value.toMap();
            QString text;
            for(const auto& key:{"title","description","location","calendar"})text+=event.value(QLatin1String(key)).toString()+QLatin1Char(' ');
            text=text.toCaseFolded();
            bool match=true;
            for(const auto& term:terms)if(!text.contains(term)){match=false;break;}
            if(!match)continue;
            const auto key=event.value("calendar").toString()+QLatin1Char('|')+event.value("uid").toString()
                +QLatin1Char('|')+event.value("start").toDateTime().toString(Qt::ISODateWithMs)
                +QLatin1Char('|')+event.value("recurrenceId").toDateTime().toString(Qt::ISODateWithMs);
            if(seen.contains(key))continue;
            seen.insert(key);
            if(matches.size()==100){emit searchReady(requestId,matches,true);return;}
            matches.append(value);
        }
    }
    emit searchReady(requestId,matches,false);
}

void CalendarStore::requestReminderWindow(int days) {
    const QDate today = QDate::currentDate();
    if (days < 1) days = 2;
    emit reminderWindowReady(eventsInRange(today, today.addDays(days)));
}

// ── Read helpers ──────────────────────────────────────────────────────

QStringList CalendarStore::calendarNamesInternal() const {
    QStringList out;
    out.reserve(int(m_calendars.size()));
    for (const auto& c : m_calendars) out << c.name;
    return out;
}

QVariantList CalendarStore::eventsInRange(const QDate& from, const QDate& to) const {
    return IcalParser::expandRange(m_events, from, to);
}

QVariantList CalendarStore::eventsOnDate(const QDate& d) const {
    QVariantList all = eventsInRange(d, d);
    QVariantList out;
    const QDateTime dayStart(d, QTime(0, 0));
    const QDateTime dayEnd(d.addDays(1), QTime(0, 0));
    for (const auto& v : all) {
        QVariantMap m = v.toMap();
        QDateTime st = m.value(QStringLiteral("start")).toDateTime();
        QDateTime en = m.value(QStringLiteral("end")).toDateTime();
        const bool allDay = m.value(QStringLiteral("allDay")).toBool();
        // All-day end is exclusive per RFC 5545. Timed events ending
        // exactly at midnight likewise don't intrude into the next day.
        const bool endsExclusiveAtMidnight = en.isValid() && en > st &&
            (allDay || en.time() == QTime(0, 0));
        const bool overlapsEnd = endsExclusiveAtMidnight ? en > dayStart : en >= dayStart;
        if (overlapsEnd && st < dayEnd) out.append(m);
    }
    return out;
}

QVariantMap CalendarStore::eventsByDate(const QDate& from, const QDate& to) const {
    QVariantMap out;
    if (!from.isValid() || !to.isValid() || from > to) return out;

    const QVariantList all = eventsInRange(from, to);
    for (const auto& v : all) {
        QVariantMap m = v.toMap();
        QDateTime st = m.value(QStringLiteral("start")).toDateTime();
        QDateTime en = m.value(QStringLiteral("end")).toDateTime();
        const bool allDay = m.value(QStringLiteral("allDay")).toBool();
        if (!st.isValid()) continue;

        QDate ds = st.date();
        QDate de = en.isValid() ? en.date() : ds;
        if (allDay && en.isValid() && en > st) {
            // All-day DTEND is exclusive per RFC 5545. Some sources emit
            // DTEND as DATE-TIME in UTC, which shifts off midnight after
            // local-zone conversion — so don't gate on en.time() == 00:00.
            de = de.addDays(-1);
        } else if (en.isValid() && en.time() == QTime(0, 0) && en > st) {
            // Timed event ending exactly at midnight — previous day
            de = de.addDays(-1);
        }
        if (de < ds) de = ds;
        if (ds < from) ds = from;
        if (de > to)   de = to;

        for (QDate d = ds; d <= de; d = d.addDays(1)) {
            const QString key = d.toString(QStringLiteral("yyyy-MM-dd"));
            QVariantList list = out.value(key).toList();
            list.append(m);
            out.insert(key, list);
        }
    }
    return out;
}

const Event* CalendarStore::findMaster(const QString& uid, const QString& calendar) const {
    const Event* match = nullptr;
    for (const Event& ev : m_events) {
        if (ev.uid != uid || ev.isOverride() || (!calendar.isEmpty() && ev.calendar != calendar)) continue;
        if (match) return nullptr;
        match = &ev;
    }
    return match;
}

const Event* CalendarStore::findOverride(const QString& uid, const QDateTime& recurrenceId,
                                         const QString& calendar) const {
    if (!recurrenceId.isValid()) return nullptr;
    const Event* match = nullptr;
    for (const Event& ev : m_events) {
        if (ev.uid != uid || !ev.isOverride() || (!calendar.isEmpty() && ev.calendar != calendar)
                || ev.recurrenceId != recurrenceId)
            continue;
        if (match) return nullptr;
        match = &ev;
    }
    return match;
}

QString CalendarStore::calendarPath(const QString& name) const {
    return m_calendarPaths.value(name);
}

QString CalendarStore::newIcsPath(const QString& calendarName, const QString& uid) const {
    QString dir = calendarPath(calendarName);
    if (dir.isEmpty()) return QString();
    QDir().mkpath(dir);
    QString safe = uid;
    safe.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]")), QStringLiteral("_"));
    if (safe.isEmpty()) safe = QUuid::createUuid().toString(QUuid::WithoutBraces);
    return dir + QLatin1Char('/') + safe + QStringLiteral(".ics");
}

// ── Mutation slots ────────────────────────────────────────────────────

void CalendarStore::addEventCmd(QString calendarName, QVariantMap fields) {
    QString error;
    bool ok = false;

    if (!m_calendarPaths.contains(calendarName)) {
        error = QStringLiteral("Unknown calendar: ") + calendarName;
    } else {
        QString uid = fields.value(QStringLiteral("uid")).toString();
        if (uid.isEmpty()) {
            uid = QUuid::createUuid().toString(QUuid::WithoutBraces) +
                  QStringLiteral("@quickshell");
        }
        fields.insert(QStringLiteral("uid"), uid);

        const QString text = IcalParser::buildIcsString(fields);
        if (text.isEmpty()) {
            error = QStringLiteral("Failed to build iCalendar text");
        } else {
            const QString path = newIcsPath(calendarName, uid);
            if (path.isEmpty()) {
                error = QStringLiteral("Calendar path not resolvable");
            } else if (Atomic::writeFile(path, text.toUtf8(), &error)) {
                ok = true;
                rescanAll();
            }
        }
    }
    emit mutationDone(ok, error);
}

void CalendarStore::editEventCmd(QString uid, QVariantMap fields,
                                 QString scopeStr, QDateTime occurrenceStart,
                                 QDateTime recurrenceId) {
    QString error;
    bool ok = false;
    const QString calendar = fields.value(QStringLiteral("calendar")).toString();

    // A valid recurrenceId addresses an OVERRIDE (moved occurrence): edit
    // it in its own file. Falling through to the master here is what used
    // to corrupt whole series when editing a moved instance.
    if (recurrenceId.isValid()) {
        if (const Event* ov = findOverride(uid, recurrenceId, calendar)) {
            ok = editOverrideInPlace(*ov, fields, &error);
            if (ok) rescanAll();
            emit mutationDone(ok, error);
            return;
        }
        error = QStringLiteral("Override not found: ") + uid;
        emit mutationDone(false, error);
        return;
    }

    const Event* master = findMaster(uid, calendar);
    if (!master) {
        error = QStringLiteral("Event not found or ambiguous: ") + uid;
    } else {
        EditScope scope = EditScope::All;
        if (!editScopeFromString(scopeStr, &scope)) {
            error = QStringLiteral("Unknown edit scope: ") + scopeStr;
            emit mutationDone(false, error);
            return;
        }
        fields.insert(QStringLiteral("uid"), uid);

        const bool recurring = !master->rruleRaw.isEmpty() && occurrenceStart.isValid();
        if (scope == EditScope::ThisInstance && recurring) {
            ok = editSingleOverride(*master, fields, occurrenceStart, &error);
        } else if (scope == EditScope::ThisAndFuture && recurring) {
            ok = editFutureOccurrences(*master, fields, occurrenceStart, &error);
        } else {
            ok = editAllInPlace(*master, fields, &error);
        }
        rescanAll();
    }
    emit mutationDone(ok, error);
}

void CalendarStore::deleteEventCmd(QString uid, QString scopeStr, QDateTime occurrenceStart,
                                   QDateTime recurrenceId, QString calendar) {
    QString error;
    bool ok = false;

    // Valid recurrenceId → the target is an override. Deleting it removes
    // the override VEVENT and adds an EXDATE at the ORIGINAL time on the
    // master, so the occurrence does not reappear.
    if (recurrenceId.isValid()) {
        if (const Event* ov = findOverride(uid, recurrenceId, calendar)) {
            const Event* master = findMaster(uid, ov->calendar);
            const auto masters = std::count_if(m_events.begin(), m_events.end(), [&](const Event& item) {
                return item.uid == uid && item.calendar == ov->calendar && !item.isOverride();
            });
            if (masters > 1)
                error = QStringLiteral("Calendar series is ambiguous: ") + uid;
            else
                ok = deleteOverride(*ov, master, &error);
            rescanAll();
        } else {
            error = QStringLiteral("Override not found: ") + uid;
        }
        emit mutationDone(ok, error);
        return;
    }

    const Event* master = findMaster(uid, calendar);
    if (!master) {
        error = QStringLiteral("Event not found or ambiguous: ") + uid;
    } else {
        EditScope scope = EditScope::All;
        if (!editScopeFromString(scopeStr, &scope)) {
            error = QStringLiteral("Unknown delete scope: ") + scopeStr;
            emit mutationDone(false, error);
            return;
        }
        const bool recurring = !master->rruleRaw.isEmpty() && occurrenceStart.isValid();
        if (scope == EditScope::ThisInstance && recurring) {
            ok = deleteSingleOccurrence(*master, occurrenceStart, &error);
        } else if (scope == EditScope::ThisAndFuture && recurring) {
            ok = deleteFutureOccurrences(*master, occurrenceStart, &error);
        } else {
            ok = deleteWholeSeries(*master, &error);
        }
        rescanAll();
    }
    emit mutationDone(ok, error);
}

// ── Mutation primitives ───────────────────────────────────────────────

bool CalendarStore::editAllInPlace(const Event& master, const QVariantMap& fields,
                                   QString* errorOut)
{
    QFile in(master.sourceFile);
    if (!in.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (errorOut) *errorOut = QStringLiteral("Cannot read ") + master.sourceFile;
        return false;
    }
    QByteArray data = in.readAll();
    in.close();

    ical::ComponentPtr root = IcalParser::parseToComponent(data);
    if (!root) {
        if (errorOut) *errorOut = QStringLiteral("Parse error in ") + master.sourceFile;
        return false;
    }
    icalcomponent* ve = findMasterVevent(root.get(), master.uid);
    if (!ve) {
        if (errorOut) *errorOut = QStringLiteral("Master VEVENT not found: ") + master.uid;
        return false;
    }

    applyMasterFields(root.get(), ve, master, fields, true);
    const QString text = IcalParser::serializeComponent(root.get());
    if (text.isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("Serialise failed");
        return false;
    }
    return Atomic::writeFile(master.sourceFile, text.toUtf8(), errorOut);
}

void CalendarStore::applyMasterFields(icalcomponent* root, icalcomponent* ve,
                                      const Event& master, const QVariantMap& fields,
                                      bool preserveStartDate) {
    // Mutate ONLY the fields present in the map — an absent key means
    // "leave as is", so a partial edit cannot blank other fields.
    if (fields.contains(QStringLiteral("title")))
        icalcomponent_set_summary(ve,
            fields.value(QStringLiteral("title")).toString().toUtf8().constData());

    if (fields.contains(QStringLiteral("description")))
        icalcomponent_set_description(ve,
            fields.value(QStringLiteral("description")).toString().toUtf8().constData());

    if (fields.contains(QStringLiteral("location")))
        icalcomponent_set_location(ve,
            fields.value(QStringLiteral("location")).toString().toUtf8().constData());

    const bool allDay = fields.contains(QStringLiteral("allDay"))
        ? fields.value(QStringLiteral("allDay")).toBool()
        : master.allDay;
    QDateTime start = fields.value(QStringLiteral("start")).toDateTime();
    QDateTime end   = fields.value(QStringLiteral("end")).toDateTime();

    // RECURRING masters keep their anchor DATE. The editor is usually
    // looking at some occurrence (its `start` carries that occurrence's
    // date) — writing it verbatim would rebase DTSTART to the viewed
    // occurrence and silently drop every earlier occurrence. A series-wide
    // edit may only adjust the time of day and the duration.
    if (preserveStartDate && master.isMaster() && !allDay && start.isValid()) {
        const qint64 duration = end.isValid() ? start.secsTo(end)
                                              : master.start.secsTo(master.end);
        start = QDateTime(master.start.date(), start.time(), start.timeRepresentation());
        end = start.addSecs(duration > 0 ? duration : 0);
    }

    // Preserve the AUTHORING zone: rewriting a TZID=Europe/X series as UTC
    // re-anchors every occurrence and shifts the series by an hour after
    // the next DST transition.
    if (start.isValid()) setDtInAuthoringZone(ve, ICAL_DTSTART_PROPERTY, start, allDay, master.timezone, root);
    if (end.isValid())   setDtInAuthoringZone(ve, ICAL_DTEND_PROPERTY,   end,   allDay, master.timezone, root);

    // CATEGORIES: clear + re-add
    if (fields.contains(QStringLiteral("categories"))) {
        clearCategories(ve);
        QStringList cats = fields.value(QStringLiteral("categories")).toStringList();
        if (!cats.isEmpty()) {
            QByteArray joined = cats.join(QLatin1Char(',')).toUtf8();
            icalcomponent_add_property(ve, icalproperty_new_categories(joined.constData()));
        }
    }

    // RRULE: only touch when the key is PRESENT and the keyword actually
    // changed (absent key = leave as is, like every other field — a partial
    // map must not strip the RRULE). Keyword-equal edits still preserve
    // complex clauses (BYDAY, INTERVAL>1, COUNT, BYSETPOS).
    const Recurrence newRec = recurrenceFromString(
        fields.value(QStringLiteral("recurrence")).toString());
    if (fields.contains(QStringLiteral("recurrence")) && newRec != master.recurrence) {
        clearRrule(ve);
        if (newRec != Recurrence::None) {
            ical::RecurrencePtr rule = ical::wrapRecurrence(icalrecurrencetype_new());
            rule->freq = toIcalFreq(newRec);
            rule->interval = 1;
            QDate until = fields.value(QStringLiteral("recurrenceUntil")).toDate();
            if (until.isValid()) {
                icaltimetype u = icaltime_null_date();
                u.year = until.year(); u.month = until.month(); u.day = until.day();
                u.is_date = 1;
                rule->until = u;
            }
            icalcomponent_add_property(ve, icalproperty_new_rrule(rule.get()));
        }
    } else if (fields.contains(QStringLiteral("recurrence")) && newRec != Recurrence::None) {
        // Recurrence keyword unchanged, but UNTIL might have changed.
        // Update UNTIL on the existing RRULE if user provided one.
        QDate newUntil = fields.value(QStringLiteral("recurrenceUntil")).toDate();
        if ((preserveStartDate || fields.contains(QStringLiteral("recurrenceUntil")))
                && newUntil != master.recurrenceUntil) {
            // Read existing rule, modify UNTIL, write back
            icalproperty* rp = icalcomponent_get_first_property(ve, ICAL_RRULE_PROPERTY);
            if (rp) {
                if (struct icalrecurrencetype* rule = icalproperty_get_rrule(rp)) {  // borrowed
                    if (newUntil.isValid()) {
                        icaltimetype u = icaltime_null_date();
                        u.year = newUntil.year(); u.month = newUntil.month(); u.day = newUntil.day();
                        u.is_date = 1;
                        rule->until = u;
                    } else {
                        rule->until = icaltime_null_time();
                    }
                    icalproperty_set_rrule(rp, rule);
                }
            }
        }
    }

    // Bump SEQUENCE
    int seq = icalcomponent_get_sequence(ve);
    icalcomponent_set_sequence(ve, seq + 1);

    // Update LAST-MODIFIED
    icalproperty* lm = icalcomponent_get_first_property(ve, ICAL_LASTMODIFIED_PROPERTY);
    icaltimetype now = icaltime_current_time_with_zone(icaltimezone_get_utc_timezone());
    if (lm) icalproperty_set_lastmodified(lm, now);
    else icalcomponent_add_property(ve, icalproperty_new_lastmodified(now));

}

// Replace DTSTART/DTEND keeping the event's authoring zone semantics:
// TZID-anchored events stay TZID-anchored, UTC stays UTC, floating stays
// floating wall-clock.
void CalendarStore::setDtInAuthoringZone(icalcomponent* ve, int propKind,
                                         const QDateTime& dt, bool asDate,
                                         const EventTimezone& tz,
                                         icalcomponent* vcal)
{
    const icalproperty_kind kind = static_cast<icalproperty_kind>(propKind);

    // Drop the existing property (there is at most one DTSTART/DTEND).
    if (icalproperty* old = icalcomponent_get_first_property(ve, kind)) {
        icalcomponent_remove_property(ve, old);
        icalproperty_free(old);
    }

    icaltimetype t;
    QString tzidParam;
    if (asDate) {
        t = IcalParser::qDateTimeToIcalTime(dt, true);
    } else if (!tz.tzid.isEmpty()) {
        icaltimezone* zone = IcalParser::resolveTimezone(tz.tzid, vcal);
        t = icaltime_from_timet_with_zone(dt.toSecsSinceEpoch(), 0, zone);
        t.zone = zone;
        tzidParam = tz.tzid;
    } else if (tz.isUtc) {
        t = IcalParser::qDateTimeToIcalTime(dt, false);
    } else {
        // Floating: wall-clock, no zone, no Z suffix.
        const QDateTime local = dt.toLocalTime();
        t = icaltime_null_time();
        t.year   = local.date().year();
        t.month  = local.date().month();
        t.day    = local.date().day();
        t.hour   = local.time().hour();
        t.minute = local.time().minute();
        t.second = local.time().second();
    }

    icalproperty* prop = (kind == ICAL_DTSTART_PROPERTY)
        ? icalproperty_new_dtstart(t)
        : icalproperty_new_dtend(t);
    if (!tzidParam.isEmpty())
        icalproperty_add_parameter(prop,
            icalparameter_new_tzid(tzidParam.toUtf8().constData()));
    icalcomponent_add_property(ve, prop);
}

// Edit an override VEVENT inside its own file, addressed by
// (UID, RECURRENCE-ID). RECURRENCE-ID itself is never touched.
bool CalendarStore::editOverrideInPlace(const Event& override_, const QVariantMap& fields,
                                        QString* errorOut)
{
    QFile in(override_.sourceFile);
    if (!in.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (errorOut) *errorOut = QStringLiteral("Cannot read ") + override_.sourceFile;
        return false;
    }
    QByteArray data = in.readAll();
    in.close();

    ical::ComponentPtr root = IcalParser::parseToComponent(data);
    if (!root) {
        if (errorOut) *errorOut = QStringLiteral("Parse error in ") + override_.sourceFile;
        return false;
    }
    icalcomponent* ve = findOverrideVevent(root.get(), override_.uid, override_.recurrenceId);
    if (!ve) {
        if (errorOut) *errorOut = QStringLiteral("Override VEVENT not found: ") + override_.uid;
        return false;
    }

    if (fields.contains(QStringLiteral("title")))
        icalcomponent_set_summary(ve,
            fields.value(QStringLiteral("title")).toString().toUtf8().constData());
    if (fields.contains(QStringLiteral("description")))
        icalcomponent_set_description(ve,
            fields.value(QStringLiteral("description")).toString().toUtf8().constData());
    if (fields.contains(QStringLiteral("location")))
        icalcomponent_set_location(ve,
            fields.value(QStringLiteral("location")).toString().toUtf8().constData());

    const bool allDay = fields.contains(QStringLiteral("allDay"))
        ? fields.value(QStringLiteral("allDay")).toBool()
        : override_.allDay;
    QDateTime start = fields.value(QStringLiteral("start")).toDateTime();
    QDateTime end   = fields.value(QStringLiteral("end")).toDateTime();
    if (start.isValid()) setDtInAuthoringZone(ve, ICAL_DTSTART_PROPERTY, start, allDay, override_.timezone, root.get());
    if (end.isValid())   setDtInAuthoringZone(ve, ICAL_DTEND_PROPERTY,   end,   allDay, override_.timezone, root.get());

    if (fields.contains(QStringLiteral("categories"))) {
        clearCategories(ve);
        QStringList cats = fields.value(QStringLiteral("categories")).toStringList();
        if (!cats.isEmpty()) {
            QByteArray joined = cats.join(QLatin1Char(',')).toUtf8();
            icalcomponent_add_property(ve, icalproperty_new_categories(joined.constData()));
        }
    }

    int seq = icalcomponent_get_sequence(ve);
    icalcomponent_set_sequence(ve, seq + 1);

    const QString text = IcalParser::serializeComponent(root.get());
    if (text.isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("Serialise failed");
        return false;
    }
    return Atomic::writeFile(override_.sourceFile, text.toUtf8(), errorOut);
}

// Remove every VEVENT with `uid` from `path`. Deletes the file when no
// VEVENT remains, otherwise rewrites it atomically.
bool CalendarStore::deleteOverride(const Event& override_, const Event* master, QString* errorOut) {
    CalendarChanges changes;
    auto* root = changes.load(override_.sourceFile, errorOut);
    if (!root) return false;
    auto* event = findOverrideVevent(root, override_.uid, override_.recurrenceId);
    if (!event) {
        if (errorOut) *errorOut = QStringLiteral("Override no longer exists");
        return false;
    }
    if (master) {
        auto* masterRoot = changes.load(master->sourceFile, errorOut);
        if (!masterRoot) return false;
        auto* series = findMasterVevent(masterRoot, master->uid);
        if (!series || !addExdate(masterRoot, series, *master, override_.recurrenceId)) {
            if (errorOut) *errorOut = QStringLiteral("Cannot prepare the original occurrence exclusion");
            return false;
        }
    }
    removeEvent(root, event);
    return changes.commit(errorOut);
}

bool CalendarStore::editSingleOverride(const Event& master, const QVariantMap& fields,
                                       const QDateTime& occurrenceStart, QString* errorOut) {
    if (std::any_of(m_events.cbegin(), m_events.cend(), [&](const Event& ev) {
            return ev.calendar == master.calendar && ev.uid == master.uid
                && ev.isOverride() && ev.recurrenceId == occurrenceStart;
        })) {
        if (errorOut) *errorOut = QStringLiteral("This occurrence already has an override; reopen it to edit");
        return false;
    }
    const auto occurrences = IcalParser::expandRange({master}, occurrenceStart.date(), occurrenceStart.date());
    QVariantMap selected;
    for (const auto& occurrence : occurrences) {
        const auto values = occurrence.toMap();
        if (values.value(QStringLiteral("start")).toDateTime() == occurrenceStart) {
            selected = values;
            break;
        }
    }
    if (selected.isEmpty()) {
        if (errorOut) *errorOut = QStringLiteral("The selected occurrence no longer exists");
        return false;
    }
    for (auto it = fields.cbegin(); it != fields.cend(); ++it) selected.insert(it.key(), it.value());
    // RECURRENCE-ID retains the value type of the original series even if
    // the replacement changes from a timed to an all-day event or vice versa.
    selected.remove(QStringLiteral("recurrenceId"));
    selected.insert(QStringLiteral("recurrence"), QStringLiteral("none"));
    auto root = IcalParser::parseToComponent(IcalParser::buildIcsString(selected).toUtf8());
    auto* event = root ? findMasterVevent(root.get(), master.uid) : nullptr;
    if (!event) {
        if (errorOut) *errorOut = QStringLiteral("Cannot build the new occurrence");
        return false;
    }
    icalcomponent_add_property(event, icalproperty_new_recurrenceid(
        IcalParser::qDateTimeToIcalTime(occurrenceStart, master.allDay)));
    const auto uid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    return CalendarChanges{}.commit(errorOut, newIcsPath(master.calendar, uid), root.get());
}

bool CalendarStore::deleteFutureOccurrences(const Event& master, const QDateTime& from,
                                            QString* errorOut) {
    if (from == master.start) return deleteWholeSeries(master, errorOut);
    return changeFutureOccurrences(master, from, nullptr, errorOut);
}

bool CalendarStore::editFutureOccurrences(const Event& master, const QVariantMap& fields,
                                          const QDateTime& from, QString* errorOut) {
    if (from == master.start) return editAllInPlace(master, fields, errorOut);
    return changeFutureOccurrences(master, from, &fields, errorOut);
}

bool CalendarStore::changeFutureOccurrences(const Event& master, const QDateTime& from,
                                           const QVariantMap* fields, QString* errorOut) {
    if (from <= master.start) {
        if (errorOut) *errorOut = QStringLiteral("The selected occurrence predates the series");
        return false;
    }
    const auto occurrences = IcalParser::expandRange({master}, from.date(), from.date());
    if (std::none_of(occurrences.begin(), occurrences.end(), [&](const QVariant& occurrence) {
            return occurrence.toMap().value(QStringLiteral("start")).toDateTime() == from;
        })) {
        if (errorOut) *errorOut = QStringLiteral("The selected occurrence no longer exists");
        return false;
    }
    if (fields) {
        const auto start = fields->value(QStringLiteral("start"), from).toDateTime();
        const bool allDay = fields->value(QStringLiteral("allDay"), master.allDay).toBool();
        const auto recurrence = fields->value(QStringLiteral("recurrence"), toString(master.recurrence)).toString();
        if (start != from || allDay != master.allDay || recurrenceFromString(recurrence) != master.recurrence) {
            const auto future = [&](const QDateTime& date) { return date >= from; };
            const bool hasFutureOverrides = std::any_of(m_events.cbegin(), m_events.cend(), [&](const Event& ev) {
                return ev.calendar == master.calendar && ev.uid == master.uid && ev.isOverride() && future(ev.recurrenceId);
            });
            if (hasFutureOverrides || std::any_of(master.exdates.cbegin(), master.exdates.cend(), future)
                    || std::any_of(master.rdates.cbegin(), master.rdates.cend(), future)) {
                if (errorOut) *errorOut = QStringLiteral("Changing the schedule would invalidate existing recurrence exceptions");
                return false;
            }
        }
    }

    CalendarChanges changes;
    auto* root = changes.load(master.sourceFile, errorOut);
    auto* series = root ? findMasterVevent(root, master.uid) : nullptr;
    auto* property = series ? icalcomponent_get_first_property(series, ICAL_RRULE_PROPERTY) : nullptr;
    auto* rule = property ? icalproperty_get_rrule(property) : nullptr;
    if (!rule || icalcomponent_count_properties(series, ICAL_RRULE_PROPERTY) != 1) {
        if (errorOut) *errorOut = QStringLiteral("Cannot split a series without exactly one recurrence rule");
        return false;
    }

    auto* startProperty = icalcomponent_get_first_property(series, ICAL_DTSTART_PROPERTY);
    auto start = icalcomponent_get_dtstart(series);
    if (startProperty) {
        if (auto* zone = icalproperty_get_first_parameter(startProperty, ICAL_TZID_PARAMETER))
            start.zone = IcalParser::resolveTimezone(QString::fromUtf8(icalparameter_get_tzid(zone)), root);
    }
    int headCount = 0;
    if (rule->count > 0) {
        auto iterator = ical::wrapRecurIter(icalrecur_iterator_new(rule, start));
        if (!iterator) {
            if (errorOut) *errorOut = QStringLiteral("Cannot expand the recurrence rule");
            return false;
        }
        for (;;) {
            const auto next = icalrecur_iterator_next(iterator.get());
            if (icaltime_is_null_time(next) || IcalParser::icalTimeToQDateTime(next) >= from) break;
            if (++headCount >= 100000 || QThread::currentThread()->isInterruptionRequested()) {
                if (errorOut) *errorOut = QStringLiteral("Recurrence limit exceeded while splitting the series");
                return false;
            }
        }
        if (headCount <= 0 || (fields && headCount >= rule->count)) {
            if (errorOut) *errorOut = QStringLiteral("No recurring instance at the split point");
            return false;
        }
    }

    const QString tailUid = QUuid::createUuid().toString(QUuid::WithoutBraces) + QStringLiteral("@quickshell");
    auto tailRoot = ical::wrapComponent(nullptr);
    if (fields) {
        tailRoot = ical::wrapComponent(icalcomponent_clone(root));
        if (!tailRoot) {
            if (errorOut) *errorOut = QStringLiteral("Cannot copy the original series");
            return false;
        }
        auto* tail = findMasterVevent(tailRoot.get(), master.uid);
        for (auto* event = icalcomponent_get_first_component(tailRoot.get(), ICAL_ANY_COMPONENT);
             event;) {
            auto* next = icalcomponent_get_next_component(tailRoot.get(), ICAL_ANY_COMPONENT);
            if (event != tail && icalcomponent_isa(event) != ICAL_VTIMEZONE_COMPONENT)
                removeEvent(tailRoot.get(), event);
            event = next;
        }
        icalcomponent_set_uid(tail, tailUid.toUtf8().constData());
        auto* tailProperty = icalcomponent_get_first_property(tail, ICAL_RRULE_PROPERTY);
        auto* tailRule = icalproperty_get_rrule(tailProperty);
        if (tailRule->count > 0) {
            tailRule->count -= headCount;
            icalproperty_set_rrule(tailProperty, tailRule);
        }
        QVariantMap values = *fields;
        if (!values.contains(QStringLiteral("start"))) {
            values.insert(QStringLiteral("start"), from);
            values.insert(QStringLiteral("end"), master.allDay
                ? from.addDays(master.start.date().daysTo(master.end.date()))
                : from.addSecs(master.start.secsTo(master.end)));
        }
        applyMasterFields(tailRoot.get(), tail, master, values, false);
    }

    if (rule->count > 0) {
        rule->count = headCount;
    } else {
        const auto last = master.allDay ? from.addDays(-1) : from.addSecs(-1);
        rule->until = IcalParser::qDateTimeToIcalTime(last, master.allDay);
    }
    icalproperty_set_rrule(property, rule);

    auto partitionDates = [&](icalcomponent* calendar, icalcomponent* event, bool keepFuture) {
        for (const auto kind : {ICAL_EXDATE_PROPERTY, ICAL_RDATE_PROPERTY}) {
            for (auto* p = icalcomponent_get_first_property(event, kind); p;) {
                auto* next = icalcomponent_get_next_property(event, kind);
                icaltimetype date;
                if (kind == ICAL_EXDATE_PROPERTY) {
                    date = icalproperty_get_exdate(p);
                } else {
                    const auto value = icalproperty_get_rdate(p);
                    date = icaltime_is_null_time(value.time) ? value.period.start : value.time;
                }
                const auto when = propertyDate(p, date, calendar);
                if (when.isValid() && (when >= from) != keepFuture) {
                    icalcomponent_remove_property(event, p);
                    icalproperty_free(p);
                }
                p = next;
            }
        }
    };
    partitionDates(root, series, false);
    if (tailRoot) partitionDates(tailRoot.get(), findMasterVevent(tailRoot.get(), tailUid), true);

    for (const auto& item : m_events) {
        if (item.calendar != master.calendar || item.uid != master.uid || !item.isOverride()
                || item.recurrenceId < from)
            continue;
        auto* calendar = changes.load(item.sourceFile, errorOut);
        if (!calendar) return false;
        auto* event = findOverrideVevent(calendar, item.uid, item.recurrenceId);
        if (!event) {
            if (errorOut) *errorOut = QStringLiteral("A recurrence override changed on disk");
            return false;
        }
        if (tailRoot && calendar == root) {
            auto* copy = icalcomponent_clone(event);
            if (!copy) {
                if (errorOut) *errorOut = QStringLiteral("Cannot copy the recurrence override");
                return false;
            }
            icalcomponent_set_uid(copy, tailUid.toUtf8().constData());
            icalcomponent_add_component(tailRoot.get(), copy);
            removeEvent(calendar, event);
        } else if (tailRoot) {
            icalcomponent_set_uid(event, tailUid.toUtf8().constData());
        } else {
            removeEvent(calendar, event);
        }
    }
    return changes.commit(errorOut, fields ? newIcsPath(master.calendar, tailUid) : QString(), tailRoot.get());
}

bool CalendarStore::deleteWholeSeries(const Event& master, QString* errorOut) {
    CalendarChanges changes;
    QSet<QString> paths{master.sourceFile};
    for (const auto& event : m_events)
        if (event.calendar == master.calendar && event.uid == master.uid) paths.insert(event.sourceFile);
    for (const auto& path : paths) {
        auto* root = changes.load(path, errorOut);
        if (!root) return false;
        for (auto* event = icalcomponent_get_first_component(root, ICAL_VEVENT_COMPONENT); event;) {
            auto* next = icalcomponent_get_next_component(root, ICAL_VEVENT_COMPONENT);
            if (QString::fromUtf8(icalcomponent_get_uid(event)) == master.uid) removeEvent(root, event);
            event = next;
        }
    }
    return changes.commit(errorOut);
}

bool CalendarStore::deleteSingleOccurrence(const Event& master, const QDateTime& occurrenceStart,
                                           QString* errorOut) {
    CalendarChanges changes;
    auto* root = changes.load(master.sourceFile, errorOut);
    auto* series = root ? findMasterVevent(root, master.uid) : nullptr;
    if (!series || !addExdate(root, series, master, occurrenceStart)) {
        if (errorOut && errorOut->isEmpty()) *errorOut = QStringLiteral("Cannot exclude the original occurrence");
        return false;
    }
    return changes.commit(errorOut);
}

// ── FSW handling ──────────────────────────────────────────────────────

void CalendarStore::handleFsEvent(const QString& path) {
    Q_UNUSED(path);
    // No self-write suppression: our own mutations already rescan
    // synchronously, so the debounced rescan this triggers is merely
    // redundant — while a suppression window silently DROPPED external
    // changes that landed inside it.
    m_debounce->start();
}

void CalendarStore::debouncedRescan() {
    rescanAll();
}

void CalendarStore::rebuildWatchPaths() {
    if (!m_watcher->directories().isEmpty())
        m_watcher->removePaths(m_watcher->directories());
    // Files too — see below.
    if (!m_watcher->files().isEmpty())
        m_watcher->removePaths(m_watcher->files());

    // Watch the FULL directory tree — the scanner descends arbitrarily
    // deep, so a one-level watch missed external edits further down.
    QStringList dirs;
    for (const auto& cal : m_calendars) {
        if (QThread::currentThread()->isInterruptionRequested()) return;
        QSet<QString> seen;
        std::function<void(const QString&)> walk = [&](const QString& dirPath) {
            const QFileInfo here(dirPath);
            if (!here.exists()) return;
            const QString canonical = here.canonicalFilePath();
            if (canonical.isEmpty() || seen.contains(canonical)) return;
            seen.insert(canonical);
            dirs << dirPath;
            const QDir d(dirPath);
            const auto sub = d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
            for (const QFileInfo& fi : sub) walk(fi.absoluteFilePath());
        };
        walk(cal.path);
    }
    if (!dirs.isEmpty()) m_watcher->addPaths(dirs);

    // Watch the .ics FILES as well, not just their directories. Qt emits
    // directoryChanged for add/remove/rename but NOT for a content edit in
    // place, so an editor that truncates and rewrites an existing .ics went
    // unnoticed until something else forced a rescan. vdirsyncer and khal
    // write atomically (temp + rename), which is why this never showed up.
    QStringList files;
    for (const QString& dirPath : std::as_const(dirs)) {
        const QDir d(dirPath);
        const auto entries = d.entryInfoList(QStringList{ QStringLiteral("*.ics") },
                                             QDir::Files);
        for (const QFileInfo& fi : entries) files << fi.absoluteFilePath();
    }
    if (!files.isEmpty()) m_watcher->addPaths(files);
}

// ── Calendar discovery ────────────────────────────────────────────────

std::vector<CalendarStore::CalendarInfo> CalendarStore::discoverCalendars() {
    std::vector<CalendarInfo> out;

    // Test seam: a fixed vdir root bypassing khal discovery. Set only by
    // the unit tests — never in production.
    const QString testRoot = qEnvironmentVariable("CALENDAR_QML_TEST_ROOT");
    if (!testRoot.isEmpty()) {
        const QDir root(testRoot);
        const auto dirs = root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QFileInfo& fi : dirs)
            out.push_back({ fi.fileName(), fi.absoluteFilePath() });
        return out;
    }

    QFile f(khalConfigPath());

    if (f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QTextStream ts(&f);
        QString currentName;
        QString currentPath;
        QString currentType = QStringLiteral("calendar");
        bool inSection = false;
        bool inCalendars = false;

        auto flush = [&]() {
            if (!currentName.isEmpty() && !currentPath.isEmpty()) {
                QString p = expandTilde(currentPath);
                if (p.endsWith(QStringLiteral("/*"))) p.chop(2);
                if (currentType == QLatin1String("discover")) {
                    QDir d(p);
                    const auto subs = d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
                    for (const QFileInfo& fi : subs) {
                        out.push_back({ currentName + QLatin1Char('/') + fi.fileName(),
                                        fi.absoluteFilePath() });
                    }
                } else {
                    out.push_back({ currentName, p });
                }
            }
            currentName.clear();
            currentPath.clear();
            currentType = QStringLiteral("calendar");
            inSection = false;
        };

        while (!ts.atEnd()) {
            QString line = ts.readLine().trimmed();
            if (line.isEmpty() || line.startsWith(QLatin1Char('#'))) continue;
            if (line.startsWith(QLatin1Char('[')) && line.endsWith(QLatin1Char(']'))) {
                if (inSection) flush();
                QString header = line.mid(1, line.size() - 2);
                if (header.startsWith(QLatin1Char('[')) && header.endsWith(QLatin1Char(']'))) {
                    if (inCalendars) {
                        currentName = header.mid(1, header.size() - 2);
                        inSection = true;
                    }
                } else {
                    inCalendars = (header == QLatin1String("calendars"));
                    if (inSection) flush();
                }
                continue;
            }
            if (!inSection) continue;
            int eq = line.indexOf(QLatin1Char('='));
            if (eq < 0) continue;
            QString key = line.left(eq).trimmed();
            QString val = cleanIniValue(line.mid(eq + 1));
            if (key == QLatin1String("path")) currentPath = val;
            else if (key == QLatin1String("type")) currentType = val;
        }
        if (inSection) flush();
        f.close();
    }

    if (out.empty()) {
        // Filesystem fallback
        QDir root(defaultStorageRoot());
        if (root.exists()) {
            const auto accounts = root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
            for (const QFileInfo& acc : accounts) {
                QDir adir(acc.absoluteFilePath());
                const auto cols = adir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
                if (cols.isEmpty()) {
                    out.push_back({ acc.fileName(), acc.absoluteFilePath() });
                } else {
                    for (const QFileInfo& col : cols)
                        out.push_back({ acc.fileName() + QLatin1Char('/') + col.fileName(),
                                        col.absoluteFilePath() });
                }
            }
        }
    }

    return out;
}
