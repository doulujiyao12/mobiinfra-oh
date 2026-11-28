import { CandidateFact, SourceEntry, WechatCollectionCard } from './DataManagerTypes';
import { collectionFileContact, wechatConversationHeader } from './CollectionChatIdentity';

const FIELD = /(?:会话类型|会话名称|会话标题|位置|发送人|聊天对象|时间原文|时间依据|时间|原文|消息内容)\s*[:：]/;

function sentence(value: string): string {
  let text = value.trim();
  if (FIELD.test(text)) {
    // Prefer the message body over OCR attribution columns. Never show a partial field list.
    const body = /(?:^|[｜|\s])(?:原文|消息内容)\s*[:：]\s*([^\n｜|]+)/.exec(text);
    if (!body) { return ''; }
    const sender = /发送人\s*[:：]\s*([^｜|\n]+?)(?=\s*([｜|\n]|聊天对象\s*[:：]))/.exec(text);
    text = body[1].split(/\s+(?:-\s*)?(?:位置|发送人|聊天对象|时间原文)\s*[:：]/)[0].trim();
    if (sender && sender[1].length <= 30) {
      const who = sender[1].trim();
      text = /^[\[【](?:图片|视频|表情包)[\]】]$/.test(text) ?
        who + '发送了' + text.slice(1, -1) : who + '说：“' + text.split(/[。！？\n]/)[0] + '”';
    }
  }
  return text.split(/[。！？\n]/)[0].trim();
}

// Offline OCR transcripts may contain several bubbles on the same page. Keep each
// speaker and their verbatim evidence together, even after log whitespace is normalized.
export function wechatTranscriptFacts(entry: SourceEntry, facts: CandidateFact[]): CandidateFact[] {
  if (!facts.length || !facts.every(fact => fact.model_notes === 'heuristic_split' || fact.model_notes === 'heuristic_atomic_split')) {
    return facts;
  }
  const messages = entry.entry_text.split(/(?:^|\s)(?:-\s*)?(?=位置\s*[:：])/).filter(part =>
    /^位置\s*[:：]/.test(part) && /[｜|]\s*原文\s*[:：]/.test(part));
  if (!messages.length) { return facts; }
  const result: CandidateFact[] = [];
  for (const message of messages) {
    const title = sentence(message);
    if (!title) { continue; }
    result.push({ summary: title, normalized_fact: message.trim(), event_date: entry.source_date, tags: [],
      model_notes: 'wechat_transcript', raw_excerpt: message.trim(), source_ref: entry.source_ref,
      source_date: entry.source_date, workflow_scene_id: entry.workflow_scene_id, dedup_text: message.trim() });
  }
  return result.length ? result : facts;
}

export function wechatCollectionCard(entry: SourceEntry, fact: CandidateFact): WechatCollectionCard {
  const contact = wechatConversationHeader(entry.entry_text) || collectionFileContact(entry.file_name);
  const summary = sentence(fact.summary) || sentence(fact.normalized_fact) || '记录了一段微信对话';
  let topic = (fact.chat_topic || '').trim();
  const standalone = topic.length < 5 || topic.length > 45 || FIELD.test(topic) ||
    /^(?:日常|工作|生活|聊天|群聊|私聊|项目|事项|问题|情况|任务|沟通|交流|讨论|相关|跟进|安排|确认|对话|其他|话题|闲聊|消息|记录|反馈|进展|互动|内容|更新|收到)+$/.test(topic);
  if (standalone) {
    topic = Array.from(summary).slice(0, 48).join('');
  }
  return { standalone: standalone, contact: contact, topic: topic, title: summary.length > 56 ? Array.from(summary).slice(0, 55).join('') + '…' : summary };
}
