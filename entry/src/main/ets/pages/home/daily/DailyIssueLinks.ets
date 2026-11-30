import { url } from '@kit.ArkTS';
import { CodexLocalArtifact } from '../../codex/CodexTypes';
import { parseMarkdownInlines } from '../../../utils/markdown/MarkdownParser';

export interface DailyLink {
  url: string;
  title: string;
  description: string;
  type: 'article' | 'video' | 'product';
  imageUrl: string;
  imageFile?: string;
}

function clean(value: string, max: number): string {
  return typeof value === 'string' ? value.trim().slice(0, max) : '';
}

// Only public web destinations belong on a recommendation card. Derive the displayed
// publisher from the actual destination, never from a model-supplied site label.
function publicUrl(value: string): url.URL | null {
  if (typeof value !== 'string' || value.length > 3000 || !/^https?:\/\//i.test(value) || /[\s\\]/.test(value)) { return null; }
  try {
    const parsed = url.URL.parseURL(value);
    const host = parsed.hostname.toLowerCase().replace(/\.$/, '');
    if (parsed.username || parsed.password || !host.includes('.') || !/\.[a-z][a-z0-9-]+$/i.test(host) ||
      /\.(?:local|localhost|internal|lan|home\.arpa)$/.test(host)) { return null; }
    return parsed;
  } catch (e) { return null; }
}

export function dailyLinkHost(link: DailyLink): string {
  return publicUrl(link.url)?.hostname.replace(/^www\./i, '') || '';
}

export function normalizeDailyLinks(values: DailyLink[] | undefined): DailyLink[] {
  const links: DailyLink[] = [];
  if (!Array.isArray(values)) { return links; }
  for (const value of values.slice(0, 12)) {
    if (!value) { continue; }
    const page = publicUrl(value.url);
    if (!page || links.some(link => link.url === page.href)) { continue; }
    const image = publicUrl(value.imageUrl);
    links.push({ url: page.href, title: clean(value.title, 110) || page.hostname,
      description: clean(value.description, 240),
      type: value.type === 'video' || value.type === 'product' ? value.type : 'article',
      imageUrl: image?.protocol === 'https:' ? image.href : '',
      imageFile: typeof value.imageFile === 'string' && /^link-cover-[1-3]\.(?:png|jpe?g|webp)$/i.test(value.imageFile) ? value.imageFile : '' });
    if (links.length === 3) { break; }
  }
  return links;
}

export function dailyLinkFile(link: DailyLink, files: CodexLocalArtifact[]): string {
  if (!link.imageFile) { return ''; }
  return files.find(file => file.name === link.imageFile && /^image\/(?:png|jpe?g|webp)$/i.test(file.mimeType))?.localPath || '';
}

// Read older deliveries without rewriting their stored body. A naked URL takes
// its title from the section; the surrounding sentence supplies the context.
export function appendTextLinks(links: DailyLink[], text: string, heading: string): void {
  if (links.length >= 3 || !/https?:\/\//i.test(text)) { return; }
  for (const line of text.split('\n')) {
    if (links.length >= 3) { return; }
    const inlines = parseMarkdownInlines(line.replace(/!\[[^\]]*\]\([^)]*\)/g, ''));
    const context = inlines.filter(span => span.type === 'text').map(span => span.text).join('')
      .replace(/https?:\/\/[^\s<>，。；、]+/gi, '').replace(/^[\s:：·—-]+|[\s:：·—-]+$/g, '');
    for (const span of inlines) {
      if (span.type === 'code') { continue; }
      const urls: string[] = span.type === 'link' ? [span.href] :
        Array.from(span.text.match(/https?:\/\/[^\s<>"，。；、）】]+/gi) || []).map(value => value.replace(/[.,;)\]]+$/, ''));
      for (const target of urls) {
        const page = publicUrl(target);
        if (!page || links.some(link => link.url === page.href)) { continue; }
        links.push({ url: page.href, title: clean(span.type === 'link' ? span.text : heading, 110) || page.hostname,
          description: clean(context, 240), type: 'article', imageUrl: '' });
        if (links.length === 3) { return; }
      }
    }
  }
}
