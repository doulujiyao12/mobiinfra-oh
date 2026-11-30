import { JSON as ArkJSON } from '@kit.ArkTS';
import { fileIo } from '@kit.CoreFileKit';
import { DataManagerFacade } from '../../../datamanager/DataManagerFacade';
import { NumberedEntry } from '../../../datamanager/DataManagerTypes';
import { parseDailyLogDocument, parseNumberedEntries, sourceAppDisplayName, deriveKeywordsFromText } from '../../../datamanager/DataManagerUtils';
import { wechatConversationHeader, collectionFileContact } from '../../../datamanager/CollectionChatIdentity';
import { PersonMemoryStore } from '../../../datamanager/PersonMemoryStore';
import { MemoryPerson } from '../../../datamanager/PersonMemory';
import { SyncWorkSlice } from '../../../datamanager/SyncWorkSlice';
import { codexReferencePeople } from '../../../utils/CodexReferenceContext';
import { CodexProfileLookup } from '../../../utils/CodexProfileLookup';
import { codexUtf8Bytes, codexUtf8Excerpt } from '../../../utils/CodexRequestBudget';
import { decodeUtf8Compat } from '../../../utils/TextEncodingCompat';
import { formatLocalDateKey } from '../../../utils/DateUtils';
import { MailStore } from '../../../utils/mail/MailStore';
import { CalendarMemoryStore } from '../../../utils/calendar/CalendarMemoryStore';
import { calendarIndexedEvents } from '../../../utils/calendar/CalendarMemoryPolicy';
import { DailySource, isDailyMailSource } from './DailyIssueContent';

function excerpt(text: string): string {
  const clean = text.replace(/!\[[^\]]*\]\([^)]*\)/g, '').replace(/data:image\/[^\s)]+/gi, '')
    .replace(/[A-Za-z0-9+/=]{80,}/g, '…').replace(/(?:验证码|校验码|verification code)\s*[:：]?\s*[0-9-]{4,10}/gi, '验证码已省略')
    .replace(/\s+/g, ' ').trim();
  if (!clean.replace(/[.…\s]+/g, '')) { return ''; }
  const head = codexUtf8Excerpt(clean, 680);
  return head.length === clean.length ? head : head + ' … ' + clean.slice(-120);
}

// Some files embed screenshots. Sample both ends of a large day in bounded windows.
async function captureEntries(path: string): Promise<NumberedEntry[]> {
  const file = await fileIo.open(path, fileIo.OpenMode.READ_ONLY);
  try {
    const size = (await fileIo.stat(file.fd)).size;
    const length = Math.min(size, 96 * 1024);
    if (!length) { return []; }
    const readWindow = async (start: number): Promise<string> => {
      fileIo.lseek(file.fd, start);
      const bytes = new Uint8Array(length);
      let count = 0;
      while (count < length) {
        const chunk = new ArrayBuffer(length - count);
        const n = await fileIo.read(file.fd, chunk);
        if (n === 0) { break; }
        bytes.set(new Uint8Array(chunk, 0, n), count); count += n;
      }
      return decodeUtf8Compat(bytes.subarray(0, count));
    };
    const head = parseNumberedEntries(parseDailyLogDocument(await readWindow(0)).body);
    if (size === length) { return head; }
    const tail = await readWindow(size - length);
    const first = tail.search(/(?:^|\n\s*\n)\d+\.\s+/);
    if (first < 0) { return head; }
    const last = parseNumberedEntries(tail.slice(first));
    const ids = new Set<number>(last.map(entry => entry.index));
    return head.filter(entry => !ids.has(entry.index)).concat(last);
  } finally { await fileIo.close(file); }
}

// Preserve speakers, dates and the actual dialogue before applying the excerpt limit.
// Capture-time fallbacks are not the time a message was sent.
function compactChat(text: string): string {
  return text.replace(/(?:-\s*)?位置[：:]\s*([^｜|\n]+)[｜|]\s*发送人[：:]\s*([^｜|\n]+)[｜|]\s*聊天对象[：:]\s*([^｜|\n]+)[｜|]((?:[^｜|\n]*[｜|])*?)\s*原文[：:]\s*/g,
    (_full: string, side: string, sender: string, recipient: string, fields: string): string => {
      const time = /(?:^|[｜|])\s*时间[：:]\s*([^｜|]+)/.exec(fields);
      const original = /时间原文[：:]\s*([^｜|]+)/.exec(fields);
      let stamp = time && !/采集时间兜底/.test(fields) ? time[1].trim() : '';
      if (/采集日期兜底/.test(fields)) { stamp = original ? original[1].trim() : ''; }
      const speaker = side.trim() === '右侧' ? '我' : sender.trim();
      return (stamp ? stamp + ' ' : '') + (/左侧.*右侧/.test(side) ? '归属待核实·' : '') + speaker + '→' + recipient.trim() + '：';
    });
}

function sampleDay(entries: NumberedEntry[]): NumberedEntry[] {
  const latest = entries.slice().reverse();
  const signals = latest.filter(entry =>
    /想(要|买|换|看|学|去|试)|打算|纠结|哪个好|怎么选|怎么样|比较|预算|收藏|追更|改签|改期|截止|最晚|到期|预约|待确认|已(完成|取消|回复)|不用了|deadline/i.test(entry.text));
  const picks = signals.slice(0, 2).concat(latest.slice(0, 2), latest.slice(-1), latest);
  const seen = new Set<number>();
  return picks.filter(entry => {
    if (seen.has(entry.index)) { return false; }
    seen.add(entry.index);
    return true;
  }).slice(0, 5);
}

function interleave<T>(groups: T[][], limit: number): T[] {
  const result: T[] = [];
  for (let i = 0; groups.some(group => i < group.length) && result.length < limit; i++) {
    for (const group of groups) {
      if (i < group.length && result.length < limit) { result.push(group[i]); }
    }
  }
  return result;
}

async function appEvidence(facade: DataManagerFacade, day: string, work: SyncWorkSlice): Promise<DailySource[]> {
  const dir = facade.storage.join(facade.paths.dailyLogRoot, day);
  const byApp = new Map<string, string[]>();
  for (const name of facade.storage.listDir(dir).filter(n => n.endsWith('.md')).sort()) {
    const app = sourceAppDisplayName(name);
    if (!byApp.has(app)) { byApp.set(app, []); }
    byApp.get(app)!.push(name);
  }
  const bySource = new Map<string, DailySource[][]>();
  for (const name of interleave(Array.from(byApp.values()), 24)) {
    await work.checkpoint();
    const path = facade.storage.join(dir, name);
    let entries: NumberedEntry[];
    try { entries = await captureEntries(path); }
    catch (e) { if (!facade.storage.exists(path)) { continue; } throw e as Error; }
    const app = sourceAppDisplayName(name);
    if (!bySource.has(app)) { bySource.set(app, []); }
    const records = sampleDay(entries).map((entry): DailySource => {
      const chat = app === '微信' ? wechatConversationHeader(entry.text) || collectionFileContact(name) : '';
      return { id: '', label: app + (chat ? ' · ' + chat : '') + ' · 记录 ' + entry.index, text: compactChat(entry.text) };
    });
    bySource.get(app)!.push(records);
  }
  // Give each app a turn, and each conversation a turn within its app.
  return interleave(Array.from(bySource.values()).map(groups => interleave(groups, 12)), 28);
}

export async function dailyIssueSources(facade: DataManagerFacade, day: string): Promise<DailySource[]> {
  const work = new SyncWorkSlice();
  await work.checkpoint();
  const out: DailySource[] = [];
  const seen = new Set<string>();
  const keywords: string[] = [];
  let wireBytes = 0;
  let characters = 0;
  const add = (label: string, raw: string): void => {
    const text = excerpt(raw);
    if (!text || seen.has(text)) { return; }
    const source: DailySource = { id: 'S' + (out.length + 1), label: codexUtf8Excerpt(label, 120), text: text };
    // The sources JSON is itself sent inside a JSON string in the turn POST.
    const encoded = ArkJSON.stringify(source);
    const bytes = codexUtf8Bytes(ArkJSON.stringify(encoded)) + 2;
    const memory = label.startsWith('个人记忆');
    // Leave room for instructions, prior titles and delivery policy under both bridge limits.
    // Keep room for fallback mail even on days filled with chats.
    const mail = isDailyMailSource(label);
    if (wireBytes + bytes > (memory ? 49000 : mail ? 45000 : 41800) ||
      characters + encoded.length + 1 > (memory ? 15500 : mail ? 14100 : 13000)) { return; }
    seen.add(text); wireBytes += bytes; characters += encoded.length + 1; out.push(source);
  };
  const dir = facade.paths.filesDir;
  const captured = await appEvidence(facade, day, work);
  const captures = captured.filter(source => !isDailyMailSource(source.label));
  const capturedMail = captured.filter(source => isDailyMailSource(source.label));
  for (const source of captures.slice(0, 8)) { add(source.label, source.text); }
  const calendar = new CalendarMemoryStore(dir);
  const calSettings = calendar.settings();
  if (calSettings.enabled && calSettings.profileEnabled) {
    const calendarDay = calendar.snapshot();
    calendarDay.occurrences = calendarDay.occurrences.filter(item =>
      formatLocalDateKey(new Date(item.start)) === day && !calendarDay.completedKeys.includes(item.key));
    calendarIndexedEvents(calendarDay, calSettings).slice(0, 5).forEach(event => add('日历安排', event.summary));
  }
  if (facade.hasBuiltIndexes()) {
    await work.checkpoint();
    const result = facade.queryIndexedEventsBounded({ keywords: [], domains: [], entities: [], date: day, month: '',
      startDate: '', endDate: '', workflowSceneIds: [], includeTodoDeadlineInTimeRange: false, limit: 36 });
    for (const event of result.events) {
      if (event.calendar || event.fact_source || event.event_id.startsWith('mail:')) { continue; }
      if (!(event.source_refs || []).some(ref => ref.startsWith(day + '/'))) { continue; }
      if (out.length < 20) {
        let detail = event.summary;
        const chat = event.chat_attribution;
        if (chat?.status === 'resolved') { detail += '（后续记录显示已解决）'; }
        if (chat?.action_owner === 'other') { detail += '（办理人：' + (chat.action_owner_name || '对方') + '）'; }
        if (event.todo?.deadline) { detail += '（记录的截止时间：' + event.todo.deadline + '）'; }
        const label = event.sources[0] || '采集摘要';
        if (isDailyMailSource(label)) { capturedMail.push({ id: '', label: label, text: detail }); }
        else { add(label, detail); }
      }
      for (const term of event.keywords || []) {
        if (term.length >= 2 && !keywords.includes(term)) { keywords.push(term); }
      }
    }
  }
  for (const source of captures.slice(8)) {
    if (out.length >= 32) { break; }
    add(source.label, source.text);
  }
  const maxAfterMail = out.length + (out.length ? 2 : 6);
  const mail = new MailStore(dir);
  const settings = mail.settings();
  if (settings.enabled && settings.aiAllowed) {
    mail.current().items.filter(item => formatLocalDateKey(new Date(item.receivedAt)) === day &&
      !item.completed && item.relevant && !item.analysisError && !!item.summary).slice(0, out.length ? 2 : 6)
      .forEach(item => add('邮件摘要', item.subject + ' · ' + item.summary));
  }
  for (const source of capturedMail) {
    if (out.length >= maxAfterMail) { break; }
    add(source.label, source.text);
  }
  if (!out.length) { return out; }
  await work.checkpoint();
  const todayText = out.map(s => s.text).join('\n');
  const terms = Array.from(new Set<string>(keywords.concat(deriveKeywordsFromText(todayText)).filter(term =>
    term.length >= 2 && todayText.toLowerCase().includes(term.toLowerCase()))));
  let people: MemoryPerson[] = [];
  try { people = codexReferencePeople(new PersonMemoryStore(dir).people(), todayText); }
  catch (e) { /* Optional context; the day's evidence remains usable on its own. */ }
  for (const person of people) {
    const name = person.values['name'] || person.values['wechat_name'];
    if (name && person.relation !== 'self') { add('个人记忆 · 人物关系', name + '，与本人的关系：' + person.label); }
    const notes = person.values['notes'] || '';
    if (notes) {
      const matched = new CodexProfileLookup((): string => notes).search(terms);
      if (matched.length) { add('个人记忆 · ' + person.label, matched[0].text); }
    }
  }
  const lookup = new CodexProfileLookup((): string => facade.loadProfileMarkdown());
  try { for (const fact of lookup.search(terms).slice(0, 4)) { add('个人记忆 · 画像', fact.text); } }
  catch (e) { /* A profile being rebuilt does not prevent delivery from today's records. */ }
  return out;
}
