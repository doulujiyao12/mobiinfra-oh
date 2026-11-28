import { JSON as ArkJSON, taskpool } from '@kit.ArkTS';
import { compatibleDailyLogText } from './DailyLogReferenceCompatibility';
import { WorkflowRunEvidence } from './WorkflowRunEvidence';
import { readWorkflowRunEvidence } from './WorkflowRunEvidenceTask';
import { SyncWorkSlice } from './SyncWorkSlice';
import { DataManagerPaths } from './DataManagerPaths';
import { DataManagerStorage } from './DataManagerStorage';
import { PersonMemoryStore } from './PersonMemoryStore';
import { eventMatchesSubjects, queryPersonFacts, mergePersonFactResults } from './PersonMemory';
import { DataPipelineModelClient, EventAnalysisFailureDetail, buildEnrichPromptPreview } from './DataPipelineModelClient';
import { EVENT_ANALYSIS_ATTEMPTS, EVENT_ANALYSIS_POLICY } from './EventAnalysisPolicy';
import { ProfileBlockCache, PROFILE_BLOCK_POLICY } from './ProfileBlockCache';
import { profileEvidenceText } from './ProfileEvidence';
import { IndexWriteBatch } from './IndexWriteBatch';
import { dataManagerInfo, dataManagerWarn } from './DataManagerLog';
import { CalendarMemoryStore } from '../utils/calendar/CalendarMemoryStore';
import { calendarProfileEvents } from '../utils/calendar/CalendarMemoryPolicy';
import {
  AggregatedRecord,
  BooleanMap,
  ConsolidatedState,
  DataManagerModelConfig,
  DataManagerProgress,
  DataManagerProgressCallback,
  DailyLogParseResult,
  DOMAIN_DISPLAY_NAMES,
  DOMAIN_KEYS,
  EntityMention,
  EventPartition,
  IndexedEvent,
  IndexedEventTodo,
  JsonMap,
  NumberedEntry,
  ProfileClaim,
  ProfileDomainState,
  ProfileModelPayload,
  ProfileState,
  QueryOptions,
  QueryResult,
  RawProfileClaim,
  NumberMap,
  StringArrayMap,
  StringMap,
  createJsonMap,
  createDataManagerProgress,
  createStringMap
} from './DataManagerTypes';
import {
  addDays,
  dateToTime,
  deriveProfileDomains,
  displayDomainName,
  entityDisplayKey,
  entityLookupKey,
  eventSearchText,
  eventSourceNames,
  indexTerms,
  isIsoDate,
  isModelEnrichmentMethod,
  monthKeyFromDate,
  normalizeEntityName,
  normalizeDomains,
  normalizeEntityMentions,
  normalizeFreeText,
  normalizeLookupText,
  normalizeProfileShortSummary,
  nowIsoLocal,
  parseNumberedEntries,
  parseDailyLogDocument,
  workflowSceneIdFromMetadata,
  publicEvent,
  runLimitedTasks,
  sourceAppDisplayName,
  sourceSearchText,
  stableUnique,
  stableUniqueNumbers,
  summarizeText
} from './DataManagerUtils';
import {
  memorySceneConfigs,
  memorySceneLabel,
  PERSONAL_INFO_MEMORY_SCENE_ID,
  normalizeMemorySceneId,
  normalizeMemorySceneIds,
  WorkflowSceneConfig
} from '../utils/WorkflowSceneConfig';
import { GalleryMemorySync } from '../utils/gallery/GalleryMemorySync';
import { ChatCollectionBatch, ChatCollectionEntry } from './DataManagerTypes';
import { CHAT_CONTEXT_POLICY, ChatCollectionContextIndex, isChatCollectionEvent } from './ChatCollectionContext';

export interface IndexBuildResult {
  // Events encountered and omitted in this build, excluding untouched history.
  failedEventCount?: number;
  sourceFiles: number;
  eventCount: number;
  profileClaimCount: number;
  updatedAt: string;
}

export interface IndexCompletion {
  profile_next_due?: number;
  event_analysis_policy?: string;
  chat_context_policy?: string;
  failed_event_count?: number;
  schema: string; revision: string; generated_at: string; event_count: number; claim_count: number;
  profile_identity: string; calendar_hash: string;
  complete: boolean;
}

type EventMap = Record<string, IndexedEvent>;
type ObjectMap = Record<string, Object>;

interface SourceManifestEntry {
  analysis_policy?: string;
  failed_event_ids?: string[];
  chat_event_revisions?: StringMap;
  sha256: string;
  event_ids: string[];
  event_input_hashes: StringMap;
  enrichment?: EnrichmentManifest;
}

type SourceManifestMap = Record<string, SourceManifestEntry>;

interface EnrichmentManifest {
  schema: string;
  mode: string;
  base_url: string;
  model_name?: string;
}
interface EventCheckpoint { hash: string; eventHash: string; event: IndexedEvent; }
interface EventFailureCheckpoint {
  hash: string; reason: string; failed_at: string;
  policy?: string; code?: string; scope?: string; attempts?: number; message?: string;
}

interface IndexManifest {
  generated_at: string;
  input_root: string;
  index_dir: string;
  run_root: string;
  enrichment: EnrichmentManifest;
  calendar_enrichment?: EnrichmentManifest;
  profile_identity?: string;
  entity_types: string[];
  sources: SourceManifestMap;
}

interface IndexSourceBuildResult {
  relativePath: string;
  sourceEntry: SourceManifestEntry;
  events: EventMap;
  reusedEvents: number;
  enrichedEvents: number;
}

interface IndexBuildCounters {
  completedSources: number;
  reusedEvents: number;
  enrichedEvents: number;
}

type EventGroupMap = Record<string, IndexedEvent[]>;
type TemporalDayMap = Record<string, TemporalDayNode[]>;
type TemporalDocumentMap = Record<string, TemporalDocument>;
type ProfileDomainMap = Record<string, ProfileDomainState>;

const DEFAULT_INDEX_SOURCE_CONCURRENCY: number = 4;
const EVENT_PARTITION_INDEX_FILE_NAME: string = 'partition-index.json';

interface InvertedDocument {
  postings: StringArrayMap;
}

interface SourceDocument {
  postings: StringArrayMap;
}

interface DomainDocument {
  postings: StringArrayMap;
}

interface WorkflowSceneDocument {
  postings: StringArrayMap;
}

interface HomeTodoDocument {
  deadline_postings: StringArrayMap;
  no_deadline_event_ids: string[];
  type_postings: StringArrayMap;
}

interface QueryTimeScope {
  hasTime: boolean;
  lower: string;
  upper: string;
}

interface EventPartitionIndex {
  schema: string;
  generated_at: string;
  partition_files: string[];
}

interface EntityDefinition {
  type: string;
  name: string;
  aliases: string[];
  event_ids: string[];
}

type EntityDefinitionMap = Record<string, EntityDefinition>;

interface EntityDocument {
  entities: EntityDefinitionMap;
  alias_postings: StringArrayMap;
  mention_assignments?: StringMap;
}

interface EntityMentionCatalogEntry {
  type: string;
  name: string;
  aliases: string[];
  event_ids: string[];
}

type EntityMentionCatalogMap = Record<string, EntityMentionCatalogEntry>;
type EntityMentionCatalogByType = Record<string, EntityMentionCatalogMap>;

interface EntityBuildStats {
  reusedMentionCount: number;
  newMentionCount: number;
  candidateCount: number;
  llmCallCount: number;
}

interface EntityCandidateScore {
  key: string;
  score: number;
  eventCount: number;
}

interface WorkflowScreenshotReference {
  key: string;
  reference: string;
  started: number;
  finished: number;
  order: number;
  scope: string;
}

interface ImageReferenceCandidate {
  batch_id: string;
  order: number;
  summary: string;
  image_path: string;
  used: boolean;
}

type ImageReferenceCandidateMap = Record<string, ImageReferenceCandidate[]>;

interface SourceImageEvidenceEntry {
  source_ref: string;
  batch_id: string;
  order: number;
  text: string;
  image_paths: string[];
}

interface SourceImageEvidence {
  schema: string;
  summary_match_policy?: string;
  source_path: string;
  resolved_runs: boolean;
  entries: SourceImageEvidenceEntry[];
}

interface PendingImageEvidence {
  relative: string;
  document: DailyLogParseResult;
}

const SOURCE_IMAGE_EVIDENCE_SCHEMA: string = 'source-image-evidence-v1';
const SUMMARY_IMAGE_MATCH_POLICY: string = 'committed-summary-v2';

const ENTITY_TYPE_KEYS: string[] = ['person', 'place', 'merchant'];


interface TemporalDayNode {
  date: string;
  event_ids: string[];
}

interface TemporalWeekNode {
  week_id: string;
  start_date: string;
  end_date: string;
  event_ids: string[];
  days: TemporalDayNode[];
}

interface TemporalDocument {
  month: string;
  event_ids: string[];
  weeks: TemporalWeekNode[];
}

export function resolveQueryLimit(selectedLength: number, requestedLimit: number): number {
  return requestedLimit > 0 ? requestedLimit : selectedLength;
}

export function isQueryResultTruncated(selectedLength: number, requestedLimit: number): boolean {
  return requestedLimit > 0 && selectedLength > requestedLimit;
}

export function isHomeTodoIndexCandidate(todo: IndexedEventTodo): boolean {
  let type = normalizeFreeText(todo.type);
  let deadline = normalizeFreeText(todo.deadline);
  if (type.length === 0 && !isIsoDate(deadline)) {
    return false;
  }
  return true;
}

export function isRecentNoDeadlineHomeTodoEvent(eventDate: string, today: string, recentDays: number): boolean {
  if (!isIsoDate(eventDate) || !isIsoDate(today)) {
    return false;
  }
  let days = Math.max(0, recentDays);
  let recentLowerBoundExclusive = addDays(today, -days);
  return eventDate > recentLowerBoundExclusive;
}

export function monthLastDateForTemporalIndex(month: string): string {
  if (!/^\d{4}-\d{2}$/.test(month)) {
    return month + '-31';
  }
  let year = Number(month.substring(0, 4));
  let monthNumber = Number(month.substring(5, 7));
  if (isNaN(year) || isNaN(monthNumber) || monthNumber < 1 || monthNumber > 12) {
    return month + '-31';
  }
  return new Date(Date.UTC(year, monthNumber, 0)).toISOString().substring(0, 10);
}

export function normalizeQueryKeywordOperator(value?: string): string {
  let normalized = normalizeFreeText(value === undefined ? '' : value).toLowerCase();
  return normalized === 'or' ? 'or' : 'and';
}

export function eventEnrichInputFingerprint(event: IndexedEvent): string {
  let fields: string[] = [
    'event_enrich_input_v1',
    event.event_id,
    event.event_date,
    event.last_seen_date,
    normalizeFreeText(event.summary),
    normalizeFreeText(event.normalized_fact),
    stableUnique(event.tags || []).sort().join('\u001d'),
    stableUnique(event.source_refs || []).sort().join('\u001d'),
    stableUniqueNumbers(event.workflow_scene_ids || []).map((sceneId: number): string => String(sceneId)).join('\u001d'),
    stableUnique(event.image_paths || []).sort().join('\u001d'),
    event.chat_context ? ArkJSON.stringify(event.chat_context) : ''
  ];
  return fields.join('\u001f');
}

export function isEventEnrichInputReusable(previousHash: string, currentHash: string, previousEventExists: boolean): boolean {
  return previousEventExists && normalizeFreeText(previousHash).length > 0 && previousHash === currentHash;
}

export function isImmutableChatEventReusable(previous: IndexedEvent | undefined, current: IndexedEvent): boolean {
  if (!previous || !isChatCollectionEvent(previous) || !isChatCollectionEvent(current)) { return false; }
  if (previous.event_id !== current.event_id || previous.event_date !== current.event_date ||
    previous.last_seen_date !== current.last_seen_date || previous.summary !== current.summary ||
    previous.normalized_fact !== current.normalized_fact ||
    ArkJSON.stringify(previous.source_refs) !== ArkJSON.stringify(current.source_refs) ||
    ArkJSON.stringify(previous.workflow_scene_ids) !== ArkJSON.stringify(current.workflow_scene_ids) ||
    ArkJSON.stringify(previous.tags) !== ArkJSON.stringify(current.tags)) { return false; }
  let before = previous.chat_context;
  let after = current.chat_context;
  if (!before) { return true; }
  if (!after || ArkJSON.stringify(before.batch_ids) !== ArkJSON.stringify(after.batch_ids)) { return false; }
  // Older completed analyses have no revision. Their sealed source data is still valid.
  return before.revision === undefined || before.revision === after.revision;
}

function profileGenerationFromModelPayload(payload: ProfileModelPayload, claims: ProfileClaim[]): string {
  let generation = normalizeFreeText(payload.generation);
  if (claims.length === 0) {
    if (generation === 'model') {
      return 'model_empty';
    }
    return generation.length > 0 ? generation : 'model_empty';
  }
  return 'model';
}

export function isProfileDomainStateReusable(domain: ProfileDomainState | undefined, eventCount: number): boolean {
  if (!domain || !Array.isArray(domain.claims)) {
    return false;
  }
  let generation = normalizeFreeText(domain.generation);
  if (generation === 'model' || generation === 'model_empty') {
    return true;
  }
  return generation === 'empty' && eventCount === 0;
}

export function buildProfileDomainStateFromPayload(domain: string, inputHash: string, eventIds: string[], eventCount: number,
  dateRange: StringMap, payload: ProfileModelPayload, claims: ProfileClaim[]): ProfileDomainState {
  let generation = profileGenerationFromModelPayload(payload, claims);
  let hasModelClaims = generation === 'model' && claims.length > 0;
  let range: StringMap = createStringMap();
  range.start_date = dateRange ? dateRange.start_date || '' : '';
  range.end_date = dateRange ? dateRange.end_date || '' : '';
  let domainState: ProfileDomainState = {
    domain: domain,
    display_name: DOMAIN_DISPLAY_NAMES[domain] || domain,
    input_hash: inputHash,
    event_ids: eventIds.slice(),
    event_count: eventCount,
    date_range: range,
    short_summary: hasModelClaims ? normalizeProfileShortSummary(payload.short_summary) : '',
    summary: hasModelClaims ? normalizeFreeText(payload.summary) : '',
    claims: hasModelClaims ? claims : [],
    generation: generation
  };
  return domainState;
}

export interface IndexSourceSelection {
  chat: boolean;
  calendar: boolean;
  statePaths: string[];
  sources?: string[];
  // Captured raw-source changes, used only to invalidate evidence caches.
  evidencePaths?: string[];
}

export class IndexService {
  private chatContexts: ChatCollectionContextIndex = new ChatCollectionContextIndex();
  private failedEventIds: Set<string> = new Set<string>();
  private paths: DataManagerPaths;
  private storage: DataManagerStorage;
  private modelClient: DataPipelineModelClient;
  private readScope: boolean = false;
  private syncEvents: EventMap | null = null;
  private dirtyMonths: BooleanMap = {};
  beginSyncRead(): void { this.readScope = true; this.syncEvents = null; }
  endSyncRead(): void { this.readScope = false; this.syncEvents = null; }
  private ensureCommitted(): void {
    if (this.storage.exists(this.paths.indexesRoot + '.pending-sync/prepared.json')) {
      IndexWriteBatch.recover(this.paths.indexesRoot, this.storage); this.syncEvents = null;
    }
  }

  constructor(paths: DataManagerPaths, storage: DataManagerStorage, modelClient: DataPipelineModelClient) {
    this.paths = paths;
    this.storage = storage;
    this.modelClient = modelClient;
    this.ensureCommitted();
  }

  async build(modelConfig: DataManagerModelConfig, progress?: DataManagerProgressCallback,
    selection?: IndexSourceSelection): Promise<IndexBuildResult> {
    this.ensureCommitted();
    let batch = new IndexWriteBatch(this.paths.indexesRoot, this.storage);
    let worker = new IndexService(this.paths, batch, this.modelClient);
    try {
      let result = await worker.buildPrepared(modelConfig, progress, selection);
      batch.commit();
      this.syncEvents = this.readScope ? worker.syncEvents : null;
      return result;
    } catch (e) { this.syncEvents = null; throw new Error((e as Error).message || '索引构建失败，请重试'); }
  }

  private async buildPrepared(modelConfig: DataManagerModelConfig, progress?: DataManagerProgressCallback,
    selection?: IndexSourceSelection): Promise<IndexBuildResult> {
    this.paths.ensureBaseDirs();
    // Source-scoped refresh reads only selected chat outputs, not pending
    // task/gallery output files or acknowledge them as manually synchronized.
    let statePaths = selection ? selection.statePaths : this.loadOutputStatePaths();
    this.emitProgress(progress, '索引', `发现 ${statePaths.length} 个整理文件`, 0, Math.max(1, statePaths.length), 62);
    dataManagerInfo(`Index build start: stateFiles=${statePaths.length}, outputsRoot=${this.paths.outputsRoot}, modelEnabled=${modelConfig.enabled}`);
    if (statePaths.length === 0) {
      dataManagerWarn('Index build found no consolidated state files.');
    }
    let enrichment = this.currentEnrichment(modelConfig);
    let previousManifest = this.loadManifest();
    let previousEvents = this.loadStoredEvents();
    let reuseAllowed = this.canReuseIndex(previousManifest, enrichment);
    let imageReferences: StringArrayMap = selection && (!selection.sources || selection.statePaths.length === 0) ? {} :
      await this.buildImageReferenceMap(statePaths, selection ? selection.evidencePaths : undefined);
    let events: EventMap = {};
    let sources: SourceManifestMap = {};
    if (selection) {
      Object.keys(previousManifest.sources).forEach((relative: string) => {
        if ((selection.sources && selection.sources.indexOf(relative) >= 0) ||
          (selection.chat && /^app-chat__(local|cloud)__\d+\.md\.state\.json$/.test(this.storage.basename(relative)))) { return; }
        let source = previousManifest.sources[relative];
        sources[relative] = { sha256: source.sha256, event_ids: source.event_ids,
          event_input_hashes: source.event_input_hashes, failed_event_ids: source.failed_event_ids || [],
          analysis_policy: source.analysis_policy,
          chat_event_revisions: source.chat_event_revisions,
          enrichment: source.enrichment || previousManifest.enrichment };
        source.event_ids.forEach((id: string) => {
          if (!previousEvents[id]) { throw new Error('历史索引不完整，请先手动同步修复'); }
          events[id] = previousEvents[id];
        });
      });
      statePaths.forEach((path: string) => {
        if (selection.sources && path.startsWith(this.paths.outputsRoot + '/') &&
          selection.sources.indexOf(this.storage.relativePath(this.paths.outputsRoot, path)) >= 0) { return; }
        if (!selection.chat || !path.startsWith(this.paths.outputsRoot + '/') ||
          !/^app-chat__(local|cloud)__\d+\.md\.state\.json$/.test(this.storage.basename(path))) {
          throw new Error('自动同步来源无效');
        }
      });
      if (!selection.calendar) {
        Object.keys(previousEvents).forEach((id: string) => {
          if (previousEvents[id].calendar) { events[id] = previousEvents[id]; }
        });
      }
    }
    let counters: IndexBuildCounters = {
      completedSources: 0,
      reusedEvents: 0,
      enrichedEvents: 0
    };
    await this.buildSourcesConcurrently(statePaths, previousManifest, previousEvents, imageReferences,
      modelConfig, events, sources, counters, progress);

    if (!selection || selection.calendar) {
      await this.buildCalendarEvents(events, previousEvents, modelConfig,
        this.sameEnrichment(previousManifest.calendar_enrichment || previousManifest.enrichment, enrichment));
    }

    let changed: BooleanMap = {};
    let oldChanged: EventMap = {};
    let newChanged: EventMap = {};
    let comparedEvents = 0;
    let retainedByReference = 0;
    stableUnique(Object.keys(previousEvents).concat(Object.keys(events))).forEach((id: string) => {
      // Unselected sources are retained by reference. Their already-published
      // event contents cannot have changed in this build.
      if (previousEvents[id] === events[id]) { retainedByReference++; return; }
      comparedEvents++;
      if (ArkJSON.stringify(previousEvents[id] || null) !== ArkJSON.stringify(events[id] || null)) {
        changed[id] = true;
        if (previousEvents[id]) { oldChanged[id] = previousEvents[id]; this.dirtyMonths[monthKeyFromDate(previousEvents[id].event_date)] = true; }
        if (events[id]) { newChanged[id] = events[id]; this.dirtyMonths[monthKeyFromDate(events[id].event_date)] = true; }
      }
    });
    dataManagerInfo('SYNC_EVENT_DELTA total=' + Object.keys(events).length + ' changed=' + Object.keys(changed).length +
      ' enriched=' + counters.enrichedEvents + ' reused=' + counters.reusedEvents +
      ' contentCompared=' + comparedEvents + ' retainedByReference=' + retainedByReference);

    this.emitProgress(progress, '写入索引', '正在写入事件索引', 85, 100, 85);
    this.writeEventPartitions(events);
    this.writePostingIndex('inverted', this.buildInvertedDocument(oldChanged).postings, this.buildInvertedDocument(newChanged).postings,
      events, changed, reuseAllowed);
    this.writePostingIndex('source', this.buildSourceDocument(oldChanged).postings, this.buildSourceDocument(newChanged).postings,
      events, changed, reuseAllowed);
    this.writePostingIndex('domain', this.buildDomainDocument(oldChanged).postings, this.buildDomainDocument(newChanged).postings,
      events, changed, reuseAllowed);
    this.storage.ensureDir(this.storage.join(this.paths.indexesRoot, 'workflow-scene'));
    this.writePostingIndex('workflow-scene', this.buildWorkflowSceneDocument(oldChanged).postings,
      this.buildWorkflowSceneDocument(newChanged).postings, events, changed, reuseAllowed);
    this.storage.ensureDir(this.storage.join(this.paths.indexesRoot, 'home-todo'));
    this.storage.writeJsonAtomic(this.storage.join(this.paths.indexesRoot, 'home-todo', 'index.json'), this.buildHomeTodoDocument(events));
    // A skipped/revoked calendar may still have old published records. Retain
    // those files, but never send unavailable calendar facts to model analysis.
    let analysisEvents = selection && !selection.calendar ? this.filterCurrentCalendarEvents(events) : events;
    let previousEntity = this.storage.readJson<EntityDocument>(this.storage.join(this.paths.indexesRoot, 'entity', 'index.json'), this.emptyEntityDocument());
    let entityDocument = await this.buildEntityDocument(analysisEvents, modelConfig, previousEntity, reuseAllowed && this.hasEntityIndexData(previousEntity));
    this.storage.writeJsonAtomic(this.storage.join(this.paths.indexesRoot, 'entity', 'index.json'), entityDocument);
    this.writeTemporalDocuments(events);
    this.emitProgress(progress, '生成画像', '正在检查画像分块', 0, this.profileDomainKeys().length, 85);
    let profile = await this.buildProfileDocument(analysisEvents, modelConfig, reuseAllowed, progress);
    dataManagerInfo(`Index profile built: eventCount=${profile.event_count}, claimCount=${profile.claim_count}`);
    this.storage.writeJsonAtomic(this.storage.join(this.paths.indexesRoot, 'profile', 'state.json'), profile as Object);
    this.storage.writeTextAtomic(this.storage.join(this.paths.indexesRoot, 'profile', 'profile.md'), this.renderProfileMarkdown(profile));

    let manifest: IndexManifest = {
      generated_at: nowIsoLocal(),
      input_root: 'workflows/profile-consolidation/outputs',
      index_dir: 'workflows/profile-consolidation/indexes',
      run_root: 'workflows/runs',
      // Unselected historical sources retain their previous model identity;
      // a partial startup update cannot mark the whole corpus as reclassified.
      enrichment: selection && !selection.sources ? previousManifest.enrichment : enrichment,
      calendar_enrichment: selection && !selection.calendar ?
        previousManifest.calendar_enrichment || previousManifest.enrichment : enrichment,
      profile_identity: this.storage.sha256Text(this.modelClient.profileCacheIdentity(modelConfig)),
      entity_types: ENTITY_TYPE_KEYS,
      sources: this.orderedSourcesByStatePaths(sources, selection ?
        Object.keys(sources).map((relative: string): string => this.storage.join(this.paths.outputsRoot, relative)) : statePaths)
    };
    this.storage.writeJsonAtomic(this.storage.join(this.paths.indexesRoot, 'manifest.json'), manifest);
    let skippedFailedEventCount = this.failedEventIds.size;
    Object.keys(sources).forEach((key: string) => (sources[key].failed_event_ids || []).forEach((id: string) => this.failedEventIds.add(id)));
    let completion: IndexCompletion = { schema: 'memory-index-completion-v1', failed_event_count: this.failedEventIds.size,
      event_analysis_policy: this.pendingFailureSources(manifest).length === 0 ? EVENT_ANALYSIS_POLICY : '',
      chat_context_policy: CHAT_CONTEXT_POLICY,
      revision: String(Date.now()) + '-' + String(Math.random()), generated_at: profile.generated_at,
      event_count: profile.event_count, claim_count: profile.claim_count,
      profile_identity: manifest.profile_identity || '', profile_next_due: this.nextProfileRollup(profile),
      calendar_hash: new CalendarMemoryStore(this.paths.filesDir).indexFingerprint(),
      // This receipt certifies a successfully published generation. Untouched
      // sources retain their own model policies; a scoped refresh must not
      // demand reclassification of all history with today's selected model.
      complete: profile.event_count === Object.keys(events).length };
    this.storage.writeJsonAtomic(this.storage.join(this.paths.indexesRoot, 'completion.json'), completion);
    this.syncEvents = events;
    dataManagerInfo(`Index build done: events=${Object.keys(events).length}, reused=${counters.reusedEvents}, enriched=${counters.enrichedEvents}, manifest=${this.storage.join(this.paths.indexesRoot, 'manifest.json')}`);
    // Keep the index handoff aligned with DataManagerFacade's collection grouping range.
    this.emitProgress(progress, '写入索引', '索引写入完成', 96, 100, 96);
    return {
      failedEventCount: skippedFailedEventCount,
      sourceFiles: statePaths.length,
      eventCount: Object.keys(events).length,
      profileClaimCount: profile.claim_count,
      updatedAt: profile.generated_at
    };
  }

  selectedSourcesNeedRefresh(selection: IndexSourceSelection, modelConfig?: DataManagerModelConfig): boolean {
    this.ensureCommitted();
    let previous = this.loadManifest();
    if (modelConfig && previous.profile_identity !== this.storage.sha256Text(this.modelClient.profileCacheIdentity(modelConfig))) {
      return true;
    }
    if (selection.chat) {
      let selected = selection.statePaths.map((path: string): string => this.storage.relativePath(this.paths.outputsRoot, path));
      if (Object.keys(previous.sources).some((relative: string): boolean =>
        /^app-chat__(local|cloud)__\d+\.md\.state\.json$/.test(this.storage.basename(relative)) && selected.indexOf(relative) < 0)) { return true; }
      for (let path of selection.statePaths) {
        let relative = this.storage.relativePath(this.paths.outputsRoot, path);
        if (!previous.sources[relative] || previous.sources[relative].sha256 !== this.storage.sha256Text(this.storage.readText(path))) { return true; }
      }
    }
    if (selection.calendar) {
      let profile = this.storage.readJson<ProfileState>(this.storage.join(this.paths.indexesRoot, 'profile', 'state.json'), this.emptyProfileState());
      if (profile.calendar_input_hash !== new CalendarMemoryStore(this.paths.filesDir).fingerprint()) { return true; }
    }
    return false;
  }

  hasCompletePublishedIndex(modelConfig?: DataManagerModelConfig): boolean {
    this.ensureCommitted();
    let manifest = this.loadManifest();
    let profile = this.storage.readJson<ProfileState | null>(this.storage.join(this.paths.indexesRoot, 'profile', 'state.json'), null);
    if (modelConfig?.enabled && this.pendingFailureSources(manifest).length > 0) { return false; }
    if (!this.hasReusableIndexLayout(manifest) || !manifest.generated_at || !profile || !profile.generated_at || !profile.domains) { return false; }
    let required = ['events/partition-index.json', 'inverted/index.json', 'source/index.json', 'domain/index.json',
      'entity/index.json', 'workflow-scene/index.json', 'home-todo/index.json', 'profile/profile.md'];
    if (required.some((relative: string): boolean => !this.storage.exists(this.storage.join(this.paths.indexesRoot, relative)))) { return false; }
    if (modelConfig && (!this.sameEnrichment(manifest.enrichment, this.currentEnrichment(modelConfig)) ||
      (manifest.profile_identity && manifest.profile_identity !== this.storage.sha256Text(this.modelClient.profileCacheIdentity(modelConfig))))) { return false; }
    let events = this.readScope && this.syncEvents !== null ? this.syncEvents : this.loadStoredEvents();
    if (this.readScope) { this.syncEvents = events; }
    if (profile.event_count !== Object.keys(events).length ||
      profile.calendar_input_hash !== new CalendarMemoryStore(this.paths.filesDir).fingerprint()) { return false; }
    let expected = modelConfig ? this.currentEnrichment(modelConfig) : manifest.enrichment;
    let calendarIds = Object.keys(events).filter((id: string): boolean => events[id].calendar !== undefined);
    if (calendarIds.length > 0 && (!this.sameEnrichment(manifest.calendar_enrichment || manifest.enrichment, expected) ||
      (expected.mode === 'model' && calendarIds.some((id: string): boolean => !isModelEnrichmentMethod(events[id].enrichment_method))))) { return false; }
    for (let relative of Object.keys(manifest.sources)) {
      let source = manifest.sources[relative];
      if (!source || !source.sha256 || !Array.isArray(source.event_ids) || !source.event_input_hashes ||
        !this.sameEnrichment(source.enrichment || manifest.enrichment, expected)) { return false; }
      if (source.event_ids.some((id: string): boolean => !events[id] || !source.event_input_hashes[id] ||
        (expected.mode === 'model' && !isModelEnrichmentMethod(events[id].enrichment_method)))) { return false; }
    }
    // Empty model results are successful outcomes too. Missing or unfinished
    // profiles must never be confused with a successfully published empty one.
    let domains = profile.domains;
    return this.profileDomainKeys().every((key: string): boolean => {
      let domain = domains[key];
      return domain !== undefined && Array.isArray(domain.event_ids) &&
        domain.event_count === domain.event_ids.length && domain.event_ids.every((id: string): boolean => events[id] !== undefined) &&
        Array.isArray(domain.claims) && domain.claims.every((claim: ProfileClaim): boolean => Array.isArray(claim.event_ids) &&
          claim.event_ids.every((id: string): boolean => domain.event_ids.indexOf(id) >= 0)) &&
        (isProfileDomainStateReusable(domain, domain.event_ids.length) ||
          (expected.mode !== 'model' && domain.generation === 'model_unavailable'));
    });
  }

  completion(): IndexCompletion | null {
    this.ensureCommitted();
    let receipt = this.storage.readJson<IndexCompletion | null>(this.storage.join(this.paths.indexesRoot, 'completion.json'), null);
    return receipt && receipt.schema === 'memory-index-completion-v1' && receipt.revision ? receipt : null;
  }

  isCompleteGeneration(revision: string, modelConfig: DataManagerModelConfig): boolean {
    let receipt = this.completion();
    return receipt !== null && receipt.complete === true && receipt.revision === revision &&
      (!modelConfig.enabled || receipt.event_analysis_policy === EVENT_ANALYSIS_POLICY) &&
      receipt.profile_identity === this.storage.sha256Text(this.modelClient.profileCacheIdentity(modelConfig)) &&
      receipt.calendar_hash === new CalendarMemoryStore(this.paths.filesDir).indexFingerprint() &&
      ['manifest.json', 'profile/state.json', 'profile/profile.md', 'events/partition-index.json',
        'inverted/index.json', 'source/index.json', 'domain/index.json', 'entity/index.json', 'workflow-scene/index.json',
        'home-todo/index.json'].every((path: string): boolean => this.storage.exists(this.storage.join(this.paths.indexesRoot, path)));
  }

  changedSourceSelection(modelConfig: DataManagerModelConfig, sources: string[], evidencePaths?: string[]): IndexSourceSelection | undefined {
    let manifest = this.loadManifest();
    // Scope follows changed content, not the model policy of unrelated sources.
    // buildSourceIndex still validates/reclassifies every selected source and
    // buildPrepared preserves the individual identities of retained sources.
    if (!this.hasReusableIndexLayout(manifest) || !manifest.generated_at) {
      dataManagerInfo('SYNC_INDEX_PLAN scope=full reason=missing-published-layout');
      return undefined;
    }
    // Upgrade only sources with unfinished event outcomes. Successfully indexed
    // history keeps its checkpoints and is not reclassified on a prompt change.
    sources = stableUnique(sources.concat(modelConfig.enabled ? this.pendingFailureSources(manifest) : []));
    // Context schema upgrades never enqueue untouched historical conversations.
    let paths = this.outputStatePathsFromIndex().filter((path: string): boolean =>
      sources.indexOf(this.storage.relativePath(this.paths.outputsRoot, path)) >= 0);
    let catalog = this.storage.readJson<JsonMap>(this.storage.join(this.paths.outputsRoot, 'state-index.json'), createJsonMap());
    // A published consolidation catalog is authoritative, including deletions.
    // Only pre-catalog installations may recover paths from the old manifest.
    if (catalog['schema'] !== 'datamanager-consolidation-output-state-index-v1') {
      sources.forEach((relative: string) => {
        let path = this.storage.join(this.paths.outputsRoot, relative);
        if (manifest.sources[relative] && this.storage.exists(path) && paths.indexOf(path) < 0) { paths.push(path); }
      });
    }
    dataManagerInfo('SYNC_INDEX_PLAN scope=changed sources=' + sources.length + ' stateFiles=' + paths.length +
      ' retainedSources=' + Object.keys(manifest.sources).filter((key: string): boolean => sources.indexOf(key) < 0).length +
      ' policyChanged=' + !this.sameEnrichment(manifest.enrichment, this.currentEnrichment(modelConfig)));
    return { chat: false, calendar: true, statePaths: paths, sources: sources, evidencePaths: evidencePaths };
  }

  private async buildCalendarEvents(events: EventMap, previous: EventMap, config: DataManagerModelConfig,
    reuseAllowed: boolean = true): Promise<void> {
    let store = new CalendarMemoryStore(this.paths.filesDir);
    let current = store.events();
    let pending: IndexedEvent[] = [];
    let enrichedMap: EventMap = {};
    let representatives: EventMap = {};
    current.forEach((event: IndexedEvent) => {
      let old = previous[event.event_id];
      let seriesKey = event.calendar ? event.calendar.seriesKey : event.event_id;
      if (reuseAllowed && old && old.normalized_fact === event.normalized_fact &&
        (isModelEnrichmentMethod(old.enrichment_method) || !config.enabled)) {
        enrichedMap[seriesKey] = old;
      }
      if (!representatives[seriesKey]) { representatives[seriesKey] = event; }
    });
    // Classify each series once; expanding a weekly series must not multiply
    // identical model requests by the number of its occurrences.
    Object.keys(representatives).forEach((key: string) => {
      if (!enrichedMap[key]) { pending.push(representatives[key]); }
    });
    let enriched = await this.enrichWithCheckpoint(pending, config);
    let keyById: StringMap = {};
    Object.keys(representatives).forEach((key: string) => keyById[representatives[key].event_id] = key);
    enriched.forEach((event: IndexedEvent) => enrichedMap[keyById[event.event_id]] = event);
    current.forEach((base: IndexedEvent) => {
      let enrichment = enrichedMap[base.calendar ? base.calendar.seriesKey : base.event_id];
      if (!enrichment && config.enabled) { return; }
      if (enrichment) {
        base.domains = enrichment.domains;
        base.entity_mentions = enrichment.entity_mentions;
        base.entities = enrichment.entities;
        base.keywords = stableUnique(base.keywords.concat(enrichment.keywords));
        base.enrichment_method = enrichment.enrichment_method;
      }
      // Model enrichment may classify topics, but cannot change dates, fabricate
      // attendance, create GUI tasks, or turn a calendar plan into a past action.
      base.profile_domains = deriveProfileDomains(base);
      events[base.event_id] = base;
    });
  }

  private loadOutputStatePaths(): string[] {
    let index = this.storage.readJson<JsonMap>(this.storage.join(this.paths.outputsRoot, 'state-index.json'), createJsonMap());
    if (index['schema'] === 'datamanager-consolidation-output-state-index-v1') {
      if (!Array.isArray(index['state_paths'])) { throw new Error('日志整理清单损坏，请重试同步'); }
      // An authoritative empty list means sources were removed. Directory scans
      // must not resurrect orphaned output states from previous synchronizations.
      let indexed = this.outputStatePathsFromIndex();
      if (indexed.some((file: string): boolean => !this.storage.exists(file))) { throw new Error('日志整理尚未完成，请重试同步'); }
      return indexed.sort();
    }
    let paths = this.storage.findFiles(this.paths.outputsRoot, '.md.state.json');
    paths = paths.concat(this.outputStatePathsFromIndex());
    return stableUnique(paths)
      .filter((path: string) => path.endsWith('.md.state.json') && this.storage.exists(path))
      .sort();
  }

  private outputStatePathsFromIndex(): string[] {
    let payload = this.storage.readJson<JsonMap>(this.storage.join(this.paths.outputsRoot, 'state-index.json'), createJsonMap());
    let value = payload['state_paths'];
    if (!Array.isArray(value)) {
      return [];
    }
    let paths: string[] = [];
    (value as string[]).forEach((item: string) => {
      let relativePath = normalizeFreeText(item);
      if (relativePath.length > 0) {
        if (relativePath.startsWith('/') || relativePath.indexOf('\\') >= 0 ||
          relativePath.split('/').some((part: string): boolean => part === '..' || part === '.')) {
          throw new Error('日志整理清单路径无效');
        }
        paths.push(this.storage.join(this.paths.outputsRoot, relativePath));
      }
    });
    // 读取整理阶段写出的产物清单，补足单测/沙箱环境无法递归枚举目录时的 state 文件来源。
    return paths;
  }

  private async buildSourcesConcurrently(statePaths: string[], previousManifest: IndexManifest,
    previousEvents: EventMap, imageReferences: StringArrayMap,
    modelConfig: DataManagerModelConfig, events: EventMap, sources: SourceManifestMap, counters: IndexBuildCounters,
    progress?: DataManagerProgressCallback): Promise<void> {
    if (statePaths.length === 0) {
      return;
    }
    let waitingSources = new Map<string, number>();
    let reportSources: (message: string) => void = (message: string): void => {
      let waiting = Array.from(waitingSources.keys());
      let stage = waiting.length > 0 ? '索引分析' : '检查索引';
      let detail = message;
      if (waiting.length > 0) {
        let names = stableUnique(waiting.map((source: string): string => sourceAppDisplayName(source)));
        let count = waiting.reduce((sum: number, source: string): number => sum + (waitingSources.get(source) || 0), 0);
        detail = '正在等待' + names.join('、') + '的模型分析（' + count + ' 条事件）；已检查 ' +
          counters.completedSources + '/' + statePaths.length + ' 个来源';
      }
      this.emitProgress(progress, stage, detail, counters.completedSources, statePaths.length,
        62 + Math.round(counters.completedSources * 22 / Math.max(1, statePaths.length)));
    };
    let tasks = statePaths.map((statePath: string): (() => Promise<IndexSourceBuildResult>) => {
      return async (): Promise<IndexSourceBuildResult> => {
        let relativePath = this.storage.relativePath(this.paths.outputsRoot, statePath);
        reportSources('检查 ' + relativePath);
        let sourceProgress: DataManagerProgressCallback = (value: DataManagerProgress): void => {
          if (value.stage === '索引分析') {
            waitingSources.set(relativePath, value.total); reportSources(value.message);
          } else if (progress) { progress(value); }
        };
        let result: IndexSourceBuildResult;
        try {
          result = await this.buildSourceIndex(statePath, relativePath, previousManifest, previousEvents,
            imageReferences, modelConfig, sourceProgress);
        } catch (e) {
          let err = e as Error;
          dataManagerWarn('SYNC_SOURCE_FAILED source=' + relativePath + ' error=' + err.message);
          throw new Error(sourceAppDisplayName(relativePath) + '：' + err.message);
        } finally { waitingSources.delete(relativePath); }
        counters.completedSources++;
        reportSources(`已检查 ${counters.completedSources}/${statePaths.length} 个整理文件，复用 ${result.reusedEvents} 条事件`);
        return result;
      };
    });
    let results = await runLimitedTasks<IndexSourceBuildResult>(tasks, DEFAULT_INDEX_SOURCE_CONCURRENCY);
    results.forEach((result: IndexSourceBuildResult) => this.mergeSourceIndexResult(result, events, sources, counters));
  }

  private mergeSourceIndexResult(result: IndexSourceBuildResult, events: EventMap, sources: SourceManifestMap,
    counters: IndexBuildCounters): void {
    Object.keys(result.events).forEach((eventId: string) => events[eventId] = result.events[eventId]);
    sources[result.relativePath] = result.sourceEntry;
    counters.reusedEvents += result.reusedEvents;
    counters.enrichedEvents += result.enrichedEvents;
  }

  private orderedSourcesByStatePaths(sources: SourceManifestMap, statePaths: string[]): SourceManifestMap {
    let ordered: SourceManifestMap = {};
    statePaths.forEach((statePath: string) => {
      let relativePath = this.storage.relativePath(this.paths.outputsRoot, statePath);
      if (sources[relativePath]) {
        ordered[relativePath] = sources[relativePath];
      }
    });
    return ordered;
  }

  private async buildSourceIndex(statePath: string, relativePath: string, previousManifest: IndexManifest,
    previousEvents: EventMap, imageReferences: StringArrayMap,
    modelConfig: DataManagerModelConfig, progress?: DataManagerProgressCallback): Promise<IndexSourceBuildResult> {
    let content = this.storage.readText(statePath, '');
    try {
      let state = ArkJSON.parse(content) as ConsolidatedState;
      if (!state || !Array.isArray(state.records)) { throw new Error('Invalid source state'); }
    } catch (e) { throw new Error('日志整理结果无法读取，请重试同步'); }
    let digest = this.storage.sha256Text(content);
    let eventIds: string[] = [];
    let eventInputHashes: StringMap = createStringMap();
    let chatEventRevisions: StringMap = createStringMap();
    let sourceEvents: EventMap = {};
    let reusedEvents = 0;
    let enrichedEventsCount = 0;
    let failedIds: string[] = [];
    let previousSource = previousManifest.sources ? previousManifest.sources[relativePath] : undefined;
    // A partial source update can use a different model from retained sources.
    // Its identity must travel with the source rather than the global manifest.
    let reuseAllowed = this.hasReusableIndexLayout(previousManifest) &&
      this.sameEnrichment(previousSource && previousSource.enrichment ? previousSource.enrichment : previousManifest.enrichment,
        this.currentEnrichment(modelConfig));
    let canReuseSource = this.canReuseSource(previousSource, digest, previousEvents);
    if (modelConfig.enabled && previousSource && (previousSource.failed_event_ids || []).length > 0 &&
      previousSource.analysis_policy !== EVENT_ANALYSIS_POLICY) { canReuseSource = false; }
    if (previousSource && previousSource.event_ids.some((id: string): boolean => {
      let event = previousEvents[id];
      if (!event || !isChatCollectionEvent(event) || !event.chat_context?.revision) { return false; }
      let context = this.chatContexts.forRefs(event.chat_context.source_refs || event.source_refs);
      return event.chat_context.revision !== context.revision;
    })) { canReuseSource = false; }
    if (modelConfig.enabled && previousSource && previousSource.event_ids.some((id: string): boolean =>
      !previousEvents[id] || !isModelEnrichmentMethod(previousEvents[id].enrichment_method))) { canReuseSource = false; }
    if (reuseAllowed && canReuseSource && previousSource) {
      failedIds = previousSource.failed_event_ids || [];
      let previousInputHashes: StringMap = previousSource.event_input_hashes;
      Object.keys(previousInputHashes).forEach((eventId: string): void => {
        eventInputHashes[eventId] = previousInputHashes[eventId];
      });
      let previousRevisions: StringMap = previousSource.chat_event_revisions || createStringMap();
      Object.keys(previousRevisions).forEach((eventId: string): void => {
        chatEventRevisions[eventId] = previousRevisions[eventId];
      });
      for (let eventId of previousSource.event_ids) {
        let reused = this.copyReusableEvent(previousEvents[eventId], relativePath, imageReferences);
        sourceEvents[reused.event_id] = reused;
        eventIds.push(reused.event_id);
        eventInputHashes[reused.event_id] = this.eventEnrichInputHash(reused);
      }
      reusedEvents += eventIds.length;
      dataManagerInfo(`Index source reused: relative=${relativePath}, events=${eventIds.length}`);
    } else {
      let baseEvents = this.baseEventsFromState(statePath, relativePath, imageReferences);
      dataManagerInfo(`Index source state: relative=${relativePath}, baseEvents=${baseEvents.length}`);
      let eventsById: EventMap = {};
      let eventsToEnrich: IndexedEvent[] = [];
      baseEvents.forEach((event: IndexedEvent) => {
        let inputHash = this.eventEnrichInputHash(event);
        eventInputHashes[event.event_id] = inputHash;
        if (event.chat_context?.revision) { chatEventRevisions[event.event_id] = event.chat_context.revision; }
        if (reuseAllowed && (this.canReuseEvent(previousSource, event.event_id, inputHash, previousEvents) ||
          isImmutableChatEventReusable(previousEvents[event.event_id], event)) &&
          (!modelConfig.enabled || isModelEnrichmentMethod(previousEvents[event.event_id].enrichment_method))) {
          let reused = this.copyReusableEvent(previousEvents[event.event_id], relativePath, imageReferences);
          if (event.chat_context) { reused.chat_context = event.chat_context; }
          eventsById[event.event_id] = reused;
          reusedEvents++;
        } else {
          eventsToEnrich.push(event);
        }
      });
      let enrichedEvents = await this.enrichWithCheckpoint(eventsToEnrich, modelConfig, progress, relativePath);
      for (let enriched of enrichedEvents) {
        enriched.profile_domains = deriveProfileDomains(enriched);
        eventsById[enriched.event_id] = enriched;
      }
      baseEvents.forEach((event: IndexedEvent) => {
        let current = eventsById[event.event_id];
        if (!current) {
          failedIds.push(event.event_id);
          return;
        }
        current.wechat_card = event.wechat_card;
        sourceEvents[current.event_id] = current;
        eventIds.push(current.event_id);
      });
      if (eventsToEnrich.length > 0 || baseEvents.length > 0) {
        dataManagerInfo(`Index source event reuse: relative=${relativePath}, reused=${baseEvents.length - eventsToEnrich.length}, enriched=${eventsToEnrich.length}`);
      }
      enrichedEventsCount += enrichedEvents.length;
    }
    let sourceEntry: SourceManifestEntry = {
      analysis_policy: EVENT_ANALYSIS_POLICY,
      sha256: digest,
      event_ids: eventIds,
      event_input_hashes: eventInputHashes,
      chat_event_revisions: chatEventRevisions,
      failed_event_ids: failedIds,
      enrichment: this.currentEnrichment(modelConfig)
    };
    return {
      relativePath: relativePath,
      sourceEntry: sourceEntry,
      events: sourceEvents,
      reusedEvents: reusedEvents,
      enrichedEvents: enrichedEventsCount
    };
  }

  query(options: QueryOptions, includeCurrentFacts: boolean = true): QueryResult {
    const history = this.queryHistory(options);
    return includeCurrentFacts ? this.withCurrentFacts(options, history) : history;
  }

  // Grouping/profile pipelines consume observations only. Editable current
  // facts participate in interactive retrieval, not historical aggregation.
  queryHistory(options: QueryOptions): QueryResult {
    this.ensureCommitted();
    let candidateIds = this.queryCandidateIds(options);
    let events = this.loadEventsByIds(candidateIds);
    return this.queryWithEvents(options, events);
  }

  private withCurrentFacts(options: QueryOptions, history: QueryResult): QueryResult {
    const current = queryPersonFacts(new PersonMemoryStore(this.paths.filesDir, this.storage).events(), options);
    return mergePersonFactResults(history, current, options.limit);
  }

  // Interactive retrieval uses the existing postings/temporal index, but does
  // not hydrate every matching historical partition before applying a limit.
  queryBounded(options: QueryOptions, candidateLimit: number = 160): QueryResult {
    this.ensureCommitted();
    const candidates = this.queryCandidateIds(options, false);
    const wanted = new Set<string>(candidates);
    const documents = this.loadTemporalDocuments();
    const selected: BooleanMap = {}; const months: string[] = [];
    const maximum = Math.max(1, Math.min(240, candidateLimit));
    let count = 0;
    for (let month of Object.keys(documents).sort().reverse()) {
      if (count >= maximum || months.length >= 8) { break; }
      const document = documents[month];
      const days = this.temporalDays(document).sort((a: TemporalDayNode, b: TemporalDayNode): number => b.date.localeCompare(a.date));
      const ids = days.length > 0 ? days.flatMap((day: TemporalDayNode): string[] => day.event_ids || []) : document.event_ids || [];
      let included = false;
      for (let id of ids) {
        if (!wanted.has(id) || selected[id]) { continue; }
        selected[id] = true; count++; included = true;
        if (count >= maximum) { break; }
      }
      if (included) { months.push(month); }
    }
    const events: EventMap = {};
    for (let month of months) { this.readWantedEventsFromPartition(this.paths.eventPartitionPath(month), selected, events); }
    const result = this.queryWithEvents(options, this.filterCurrentCalendarEvents(events));
    result.events_truncated = result.events_truncated || count < candidates.length;
    return this.withCurrentFacts(options, result);
  }

  queryWithEvents(options: QueryOptions, events: Record<string, IndexedEvent>): QueryResult {
    let ids = Object.keys(events);
    let keywordOperator = normalizeQueryKeywordOperator(options.keywordOperator);
    let timeScope = this.queryTimeScope(options);
    let includeTodoDeadline = this.includeTodoDeadlineInTimeRange(options, timeScope);
    dataManagerInfo(`Index query: events=${ids.length}, keywords=${options.keywords.join(',')}, keywordOperator=${keywordOperator}, domains=${options.domains.join(',')}, limit=${options.limit}`);
    let matching: BooleanMap = {};
    ids.forEach((id: string) => matching[id] = true);

    if (timeScope.hasTime) {
      ids.forEach((id: string) => {
        matching[id] = matching[id] && this.eventMatchesTimeScope(events[id], timeScope, includeTodoDeadline);
      });
    }

    if (options.keywords.length > 0) {
      let inverted = this.storage.readJson<InvertedDocument>(this.storage.join(this.paths.indexesRoot, 'inverted', 'index.json'), this.emptyInvertedDocument());
      let sourceDocument = this.storage.readJson<SourceDocument>(this.storage.join(this.paths.indexesRoot, 'source', 'index.json'), this.emptySourceDocument());
      let invertedPostings = inverted.postings || {};
      let sourcePostings = sourceDocument.postings || {};
      let keywordMatches: BooleanMap = {};
      if (keywordOperator === 'and') {
        ids.forEach((id: string) => keywordMatches[id] = true);
      }
      for (let keyword of options.keywords) {
        let contentIds = this.indexedTextMatchIds(keyword, events, invertedPostings, eventSearchText);
        let sourceIds = this.indexedTextMatchIds(keyword, events, sourcePostings, sourceSearchText);
        ids.forEach((id: string) => {
          let matched = contentIds[id] === true || sourceIds[id] === true;
          if (keywordOperator === 'or') {
            keywordMatches[id] = keywordMatches[id] === true || matched;
          } else {
            keywordMatches[id] = keywordMatches[id] === true && matched;
          }
        });
      }
      ids.forEach((id: string) => matching[id] = matching[id] && keywordMatches[id] === true);
    }

    if (options.domains.length > 0) {
      let domainDocument = this.storage.readJson<DomainDocument>(this.storage.join(this.paths.indexesRoot, 'domain', 'index.json'), this.emptyDomainDocument());
      let postings = domainDocument.postings || {};
      let domainIds: BooleanMap = {};
      options.domains.forEach((domain: string) => {
        (postings[domain] || []).forEach((id: string) => domainIds[id] = true);
      });
      ids.forEach((id: string) => matching[id] = matching[id] && domainIds[id] === true);
    }

    let workflowSceneIds = normalizeMemorySceneIds(options.workflowSceneIds || []);
    if (workflowSceneIds.length > 0) {
      let selectedScenes = this.setFromNumbers(workflowSceneIds);
      ids.forEach((id: string) => {
        let sceneMatch = false;
        normalizeMemorySceneIds(events[id].workflow_scene_ids || []).forEach((sceneId: number) => {
          if (selectedScenes[String(sceneId)] === true) {
            sceneMatch = true;
          }
        });
        matching[id] = matching[id] && sceneMatch;
      });
    }

    if (options.entities.length > 0) {
      let entityIds = this.entityMatchIds(options.entities);
      ids.forEach((id: string) => matching[id] = matching[id] && entityIds[id] === true);
    }

    let selected = ids
      .filter((id: string) => matching[id] && eventMatchesSubjects(events[id], options.subjectIds))
      .map((id: string) => events[id])
      .sort((left: IndexedEvent, right: IndexedEvent) => {
        let leftSortDate = this.querySortDate(left, includeTodoDeadline);
        let rightSortDate = this.querySortDate(right, includeTodoDeadline);
        if (leftSortDate !== rightSortDate) {
          return rightSortDate.localeCompare(leftSortDate);
        }
        return right.event_id.localeCompare(left.event_id);
      });
    let limit = resolveQueryLimit(selected.length, options.limit);
    return {
      total_events: selected.length,
      events: selected.slice(0, limit).map((event: IndexedEvent) => publicEvent(event)),
      events_truncated: isQueryResultTruncated(selected.length, options.limit)
    };
  }

  loadProfileState(): ProfileState {
    this.ensureCommitted();
    let profile = this.storage.readJson<ProfileState>(this.storage.join(this.paths.indexesRoot, 'profile', 'state.json'), this.emptyProfileState());
    if (profile.calendar_input_hash !== new CalendarMemoryStore(this.paths.filesDir).fingerprint()) {
      Object.keys(profile.domains).forEach((key: string) => {
        let domain = profile.domains[key];
        let current = domain.claims.filter((claim: ProfileClaim): boolean =>
          !claim.event_ids.some((id: string): boolean => id.startsWith('calendar:')));
        if (current.length !== domain.claims.length) {
          domain.claims = current;
          domain.summary = ''; domain.short_summary = ''; domain.input_hash = ''; domain.generation = 'stale';
        }
      });
      profile.claim_count = this.profileClaimCount(profile);
    }
    return profile;
  }

  loadProfileMarkdown(): string {
    let profile = this.loadProfileState();
    return profile.event_count > 0 ? this.renderProfileMarkdown(profile) : '';
  }

  loadEvents(): EventMap {
    this.ensureCommitted();
    if (this.readScope && this.syncEvents !== null) { return this.filterCurrentCalendarEvents(this.syncEvents); }
    let result = this.loadStoredEvents();
    if (this.readScope) { this.syncEvents = result; }
    return this.filterCurrentCalendarEvents(result);
  }

  private loadStoredEvents(): EventMap {
    let result: EventMap = {};
    let eventDir = this.storage.join(this.paths.indexesRoot, 'events');
    this.eventPartitionNames().forEach((name: string) => {
      let partition = this.storage.readJson<EventPartition>(this.storage.join(eventDir, name), { month: '', events: [] });
      if (partition && Array.isArray(partition.events)) {
        partition.events.forEach((event: IndexedEvent) => result[event.event_id] = this.copyEvent(event));
      }
    });
    return result;
  }

  private filterCurrentCalendarEvents(events: EventMap): EventMap {
    let current: EventMap = {};
    let result: EventMap = {};
    new CalendarMemoryStore(this.paths.filesDir).events().forEach((event: IndexedEvent) => current[event.event_id] = event);
    Object.keys(events).forEach((id: string) => {
      if (!id.startsWith('calendar:') || (current[id] && current[id].normalized_fact === events[id].normalized_fact)) {
        result[id] = events[id];
      }
    });
    return result;
  }

  loadEventsByIds(eventIds: string[]): EventMap {
    this.ensureCommitted();
    const current: EventMap = {};
    if (eventIds.some((id: string): boolean => id.startsWith('person-fact:'))) {
      new PersonMemoryStore(this.paths.filesDir, this.storage).events().forEach((event: IndexedEvent): void => {
        if (eventIds.includes(event.event_id)) { current[event.event_id] = event; }
      });
    }
    if (eventIds.length > 0 && eventIds.every((id: string): boolean => id.startsWith('person-fact:'))) { return current; }
    if (this.readScope) {
      let all = this.loadEvents(); let selected: EventMap = {};
      stableUnique(eventIds).forEach((id: string) => { if (all[id]) { selected[id] = this.copyEvent(all[id]); } });
      Object.keys(current).forEach((id: string): void => { selected[id] = current[id]; });
      return selected;
    }
    let result: EventMap = {};
    let uniqueIds = stableUnique(eventIds.filter((id: string): boolean => !id.startsWith('person-fact:')));
    if (uniqueIds.length === 0) {
      return current;
    }
    let wanted: BooleanMap = {};
    uniqueIds.forEach((id: string) => wanted[id] = true);
    let eventDir = this.storage.join(this.paths.indexesRoot, 'events');
    let months = this.eventMonthsForIds(wanted);
    let loadedPartitions: BooleanMap = {};
    let partitionNames = months.length > 0 ? months.map((month: string) => month + '.json') :
      this.eventPartitionNames();
    partitionNames.forEach((name: string) => {
      loadedPartitions[name] = true;
      this.readWantedEventsFromPartition(this.storage.join(eventDir, name), wanted, result);
    });
    if (Object.keys(result).length < uniqueIds.length) {
      this.eventPartitionNames()
        .filter((name: string) => loadedPartitions[name] !== true)
        .forEach((name: string) => this.readWantedEventsFromPartition(this.storage.join(eventDir, name), wanted, result));
    }
    Object.keys(current).forEach((id: string): void => { result[id] = current[id]; });
    return this.filterCurrentCalendarEvents(result);
  }

  private eventPartitionNames(): string[] {
    let eventDir = this.storage.join(this.paths.indexesRoot, 'events');
    let names = this.storage.listDir(eventDir)
      .filter((name: string) => name.endsWith('.json') && name !== EVENT_PARTITION_INDEX_FILE_NAME);
    let partitionIndex = this.storage.readJson<JsonMap>(this.storage.join(eventDir, EVENT_PARTITION_INDEX_FILE_NAME), createJsonMap());
    let value = partitionIndex['partition_files'];
    if (Array.isArray(value)) {
      names = names.concat((value as string[]).map((item: string): string => normalizeFreeText(item)));
    }
    // 事件分区按月写入，清单用于目录枚举不可用的环境；只保留分区文件名，排除清单自身。
    return stableUnique(names)
      .filter((name: string) => /^\d{4}-\d{2}\.json$/.test(name))
      .sort();
  }

  loadHomeTodoCandidateEvents(today: string, noDeadlineRecentDays: number): EventMap {
    this.ensureCommitted();
    let document = this.storage.readJson<HomeTodoDocument>(
      this.storage.join(this.paths.indexesRoot, 'home-todo', 'index.json'), this.emptyHomeTodoDocument());
    let deadlineEventIds: string[] = [];
    let deadlinePostings = document.deadline_postings || {};
    Object.keys(deadlinePostings).sort().forEach((deadline: string) => {
      if (isIsoDate(deadline) && isIsoDate(today) && deadline >= today) {
        deadlineEventIds = deadlineEventIds.concat(deadlinePostings[deadline] || []);
      }
    });
    let result = this.loadEventsByIds(stableUnique(deadlineEventIds));
    let noDeadlineEvents = this.loadEventsByIds(stableUnique(document.no_deadline_event_ids || []));
    Object.keys(noDeadlineEvents).forEach((eventId: string) => {
      let event = noDeadlineEvents[eventId];
      if (isRecentNoDeadlineHomeTodoEvent(event.event_date, today, noDeadlineRecentDays)) {
        result[eventId] = event;
      }
    });
    return result;
  }

  private queryCandidateIds(options: QueryOptions, allowLegacy: boolean = true): string[] {
    let candidate: BooleanMap | null = null;
    let timeScope = this.queryTimeScope(options);
    let temporalIds = this.temporalCandidateIds(options);
    if (temporalIds !== null) {
      let timeIds = temporalIds;
      if (this.includeTodoDeadlineInTimeRange(options, timeScope)) {
        timeIds = this.unionCandidates(timeIds, this.todoDeadlineCandidateIds(timeScope));
      }
      candidate = this.intersectCandidate(candidate, timeIds);
    }

    if (options.keywords.length > 0) {
      let inverted = this.storage.readJson<InvertedDocument>(this.storage.join(this.paths.indexesRoot, 'inverted', 'index.json'), this.emptyInvertedDocument());
      let sourceDocument = this.storage.readJson<SourceDocument>(this.storage.join(this.paths.indexesRoot, 'source', 'index.json'), this.emptySourceDocument());
      let invertedPostings = inverted.postings || {};
      let sourcePostings = sourceDocument.postings || {};
      let keywordOperator = normalizeQueryKeywordOperator(options.keywordOperator);
      let keywordCandidate: BooleanMap | null = null;
      for (let keyword of options.keywords) {
        let keywordIds = this.keywordCandidateIds(keyword, invertedPostings, sourcePostings);
        if (keywordIds !== null) {
          if (keywordOperator === 'or') {
            keywordCandidate = this.unionCandidates(keywordCandidate, keywordIds);
          } else {
            keywordCandidate = this.intersectCandidate(keywordCandidate, keywordIds);
          }
        }
      }
      if (keywordCandidate !== null) {
        candidate = this.intersectCandidate(candidate, keywordCandidate);
      }
    }

    if (options.domains.length > 0) {
      let domainDocument = this.storage.readJson<DomainDocument>(this.storage.join(this.paths.indexesRoot, 'domain', 'index.json'), this.emptyDomainDocument());
      let postings = domainDocument.postings || {};
      let domainIds: BooleanMap = {};
      options.domains.forEach((domain: string) => {
        (postings[domain] || []).forEach((id: string) => domainIds[id] = true);
      });
      candidate = this.intersectCandidate(candidate, domainIds);
    }

    let workflowSceneIds = normalizeMemorySceneIds(options.workflowSceneIds || []);
    if (workflowSceneIds.length > 0) {
      let sceneDocument = this.storage.readJson<WorkflowSceneDocument>(this.storage.join(this.paths.indexesRoot, 'workflow-scene', 'index.json'), this.emptyWorkflowSceneDocument());
      let postings = sceneDocument.postings || {};
      let selectedScenes = this.setFromNumbers(workflowSceneIds);
      let sceneIds: BooleanMap = {};
      Object.keys(postings).forEach((sceneKey: string) => {
        let numericSceneId = Number(sceneKey);
        if (isNaN(numericSceneId) || selectedScenes[String(normalizeMemorySceneId(numericSceneId))] !== true) {
          return;
        }
        (postings[sceneKey] || []).forEach((id: string) => sceneIds[id] = true);
      });
      candidate = this.intersectCandidate(candidate, sceneIds);
    }

    if (options.entities.length > 0) {
      candidate = this.intersectCandidate(candidate, this.entityMatchIds(options.entities));
    }

    if (candidate === null) {
      return this.allEventIds(allowLegacy);
    }
    return Object.keys(candidate).filter((id: string) => candidate![id] === true).sort();
  }

  private keywordCandidateIds(keyword: string, invertedPostings: StringArrayMap, sourcePostings: StringArrayMap): BooleanMap | null {
    let contentIds = this.postingCandidateIds(keyword, invertedPostings);
    let sourceIds = this.postingCandidateIds(keyword, sourcePostings);
    if (contentIds === null && sourceIds === null) {
      return null;
    }
    return this.unionCandidates(contentIds, sourceIds);
  }

  private postingCandidateIds(keyword: string, postings: StringArrayMap): BooleanMap | null {
    let compactKeyword = normalizeLookupText(keyword);
    if (compactKeyword.length === 0) {
      return null;
    }
    let terms = indexTerms(compactKeyword);
    if (terms.length === 0) {
      return null;
    }
    let candidate: BooleanMap | null = null;
    terms.forEach((term: string) => {
      candidate = this.intersectCandidate(candidate, this.setFromIds(postings[term] || []));
    });
    return candidate === null ? {} : candidate;
  }

  private temporalCandidateIds(options: QueryOptions): BooleanMap | null {
    let scope = this.queryTimeScope(options);
    if (!scope.hasTime) {
      return null;
    }
    let documents = this.loadTemporalDocuments();
    if (Object.keys(documents).length === 0) {
      return null;
    }
    if (options.date.length > 0) {
      return this.setFromIds(this.eventIdsForDate(options.date, documents));
    }
    if (options.month.length > 0) {
      let document = documents[options.month];
      return this.setFromIds(document ? (document.event_ids || []) : []);
    }
    let ids: string[] = [];
    Object.keys(documents).sort().forEach((month: string) => {
      let document = documents[month];
      let days = this.temporalDays(document);
      if (days.length === 0) {
        if (this.monthOverlapsRange(month, scope.lower, scope.upper)) {
          ids = ids.concat(document.event_ids || []);
        }
        return;
      }
      days.forEach((day: TemporalDayNode) => {
        if (day.date >= scope.lower && day.date <= scope.upper) {
          ids = ids.concat(day.event_ids || []);
        }
      });
    });
    return this.setFromIds(ids);
  }

  private queryTimeScope(options: QueryOptions): QueryTimeScope {
    if (options.date.length > 0) {
      return {
        hasTime: true,
        lower: options.date,
        upper: options.date
      };
    }
    if (options.month.length > 0) {
      return {
        hasTime: true,
        lower: options.month + '-01',
        upper: this.monthLastDate(options.month)
      };
    }
    if (options.startDate.length > 0 || options.endDate.length > 0) {
      return {
        hasTime: true,
        lower: options.startDate.length > 0 ? options.startDate : '0000-01-01',
        upper: options.endDate.length > 0 ? options.endDate : '9999-12-31'
      };
    }
    return {
      hasTime: false,
      lower: '',
      upper: ''
    };
  }

  private includeTodoDeadlineInTimeRange(options: QueryOptions, scope: QueryTimeScope): boolean {
    return options.includeTodoDeadlineInTimeRange === true && scope.hasTime;
  }

  private eventMatchesTimeScope(event: IndexedEvent, scope: QueryTimeScope, includeTodoDeadline: boolean): boolean {
    if (!scope.hasTime) {
      return true;
    }
    if (event.event_date >= scope.lower && event.event_date <= scope.upper) {
      return true;
    }
    if (!includeTodoDeadline) {
      return false;
    }
    let deadline = normalizeFreeText(event.todo.deadline);
    return isIsoDate(deadline) && deadline >= scope.lower && deadline <= scope.upper;
  }

  private querySortDate(event: IndexedEvent, preferTodoDeadline: boolean): string {
    let deadline = normalizeFreeText(event.todo.deadline);
    if (preferTodoDeadline && isIsoDate(deadline)) {
      return deadline;
    }
    return event.event_date;
  }

  private todoDeadlineCandidateIds(scope: QueryTimeScope): BooleanMap {
    if (!scope.hasTime) {
      return {};
    }
    let document = this.storage.readJson<HomeTodoDocument>(
      this.storage.join(this.paths.indexesRoot, 'home-todo', 'index.json'), this.emptyHomeTodoDocument());
    let ids: string[] = [];
    let deadlinePostings = document.deadline_postings || {};
    Object.keys(deadlinePostings).sort().forEach((deadline: string) => {
      if (isIsoDate(deadline) && deadline >= scope.lower && deadline <= scope.upper) {
        ids = ids.concat(deadlinePostings[deadline] || []);
      }
    });
    return this.setFromIds(stableUnique(ids));
  }

  private eventIdsForDate(date: string, documents: TemporalDocumentMap): string[] {
    let month = monthKeyFromDate(date);
    if (month.length === 0) {
      return [];
    }
    let document = documents[month];
    if (!document) {
      return [];
    }
    let ids: string[] = [];
    this.temporalDays(document).forEach((day: TemporalDayNode) => {
      if (day.date === date) {
        ids = ids.concat(day.event_ids || []);
      }
    });
    return ids;
  }

  private temporalDays(document: TemporalDocument): TemporalDayNode[] {
    let days: TemporalDayNode[] = [];
    (document.weeks || []).forEach((week: TemporalWeekNode) => {
      days = days.concat(week.days || []);
    });
    return days;
  }

  private monthOverlapsRange(month: string, lower: string, upper: string): boolean {
    let first = month + '-01';
    let last = this.monthLastDate(month);
    return first <= upper && last >= lower;
  }

  private allEventIds(allowLegacy: boolean = true): string[] {
    let documents = this.loadTemporalDocuments();
    let ids: string[] = [];
    Object.keys(documents).sort().forEach((month: string) => {
      ids = ids.concat(documents[month].event_ids || []);
    });
    ids = stableUnique(ids).sort();
    return ids.length > 0 || !allowLegacy ? ids : Object.keys(this.loadEvents()).sort();
  }

  private eventMonthsForIds(wanted: BooleanMap): string[] {
    let documents = this.loadTemporalDocuments();
    let months: string[] = [];
    Object.keys(documents).sort().forEach((month: string) => {
      let document = documents[month];
      for (let id of document.event_ids || []) {
        if (wanted[id] === true) {
          months.push(month);
          break;
        }
      }
    });
    return stableUnique(months).sort();
  }

  private readWantedEventsFromPartition(path: string, wanted: BooleanMap, out: EventMap): void {
    let partition = this.storage.readJson<EventPartition>(path, { month: '', events: [] });
    if (!partition || !Array.isArray(partition.events)) {
      return;
    }
    partition.events.forEach((event: IndexedEvent) => {
      if (wanted[event.event_id] === true) {
        out[event.event_id] = this.copyEvent(event);
      }
    });
  }

  private setFromIds(ids: string[]): BooleanMap {
    let result: BooleanMap = {};
    ids.forEach((id: string) => result[id] = true);
    return result;
  }

  private setFromNumbers(values: number[]): BooleanMap {
    let result: BooleanMap = {};
    values.forEach((value: number) => result[String(value)] = true);
    return result;
  }

  private intersectCandidate(left: BooleanMap | null, right: BooleanMap): BooleanMap {
    if (left === null) {
      return this.setFromIds(Object.keys(right).filter((id: string) => right[id] === true));
    }
    let result: BooleanMap = {};
    Object.keys(left).forEach((id: string) => {
      if (left[id] === true && right[id] === true) {
        result[id] = true;
      }
    });
    return result;
  }

  private unionCandidates(left: BooleanMap | null, right: BooleanMap | null): BooleanMap {
    let result: BooleanMap = {};
    if (left !== null) {
      Object.keys(left).forEach((id: string) => {
        if (left[id] === true) {
          result[id] = true;
        }
      });
    }
    if (right !== null) {
      Object.keys(right).forEach((id: string) => {
        if (right[id] === true) {
          result[id] = true;
        }
      });
    }
    return result;
  }

  private currentEnrichment(modelConfig: DataManagerModelConfig): EnrichmentManifest {
    let enrichment: EnrichmentManifest = {
      schema: 'todo_signal_agent_task',
      mode: modelConfig.enabled ? 'model' : 'heuristic',
      base_url: modelConfig.baseUrl,
      model_name: modelConfig.model || ''
    };
    return enrichment;
  }

  private loadManifest(): IndexManifest {
    return this.storage.readJson<IndexManifest>(this.storage.join(this.paths.indexesRoot, 'manifest.json'), this.emptyManifest());
  }

  private canReuseIndex(previousManifest: IndexManifest, enrichment: EnrichmentManifest): boolean {
    return this.hasReusableIndexLayout(previousManifest) && this.sameEnrichment(previousManifest.enrichment, enrichment);
  }

  private hasReusableIndexLayout(previousManifest: IndexManifest): boolean {
    if (!previousManifest || !previousManifest.enrichment || !previousManifest.sources) {
      return false;
    }
    return previousManifest.input_root === 'workflows/profile-consolidation/outputs' &&
      previousManifest.index_dir === 'workflows/profile-consolidation/indexes' &&
      this.sameStringArrays(previousManifest.entity_types || [], ENTITY_TYPE_KEYS);
  }

  private sameEnrichment(previous: EnrichmentManifest | undefined, current: EnrichmentManifest): boolean {
    return previous !== undefined && previous.schema === current.schema && previous.mode === current.mode &&
      previous.base_url === current.base_url && (previous.model_name || '') === (current.model_name || '');
  }

  private canReuseSource(previousSource: SourceManifestEntry | undefined, digest: string, previousEvents: EventMap): boolean {
    if (!previousSource || previousSource.sha256 !== digest || !Array.isArray(previousSource.event_ids) ||
      (previousSource.event_ids.length === 0 && !(previousSource.failed_event_ids && previousSource.failed_event_ids.length > 0)) ||
      !previousSource.event_input_hashes) {
      return false;
    }
    for (let eventId of previousSource.event_ids) {
      if (!previousEvents[eventId] || normalizeFreeText(previousSource.event_input_hashes[eventId]).length === 0) {
        return false;
      }
    }
    return true;
  }

  private canReuseEvent(previousSource: SourceManifestEntry | undefined, eventId: string, currentInputHash: string, previousEvents: EventMap): boolean {
    if (!previousSource || !previousSource.event_input_hashes) {
      return false;
    }
    return isEventEnrichInputReusable(previousSource.event_input_hashes[eventId], currentInputHash, previousEvents[eventId] !== undefined);
  }

  private sameStringArrays(left: string[], right: string[]): boolean {
    if (left.length !== right.length) {
      return false;
    }
    for (let index = 0; index < left.length; index++) {
      if (left[index] !== right[index]) {
        return false;
      }
    }
    return true;
  }

  private copyEvent(event: IndexedEvent): IndexedEvent {
    let copied: IndexedEvent = {
      wechat_card: event.wechat_card,
      subjects: event.subjects,
      fact_source: event.fact_source,
      calendar: event.calendar,
      chat_context: event.chat_context,
      chat_attribution: event.chat_attribution,
      event_id: event.event_id,
      source_state_file: event.source_state_file,
      record_id: event.record_id,
      event_date: event.event_date,
      last_seen_date: event.last_seen_date,
      summary: event.summary,
      normalized_fact: event.normalized_fact,
      tags: (event.tags || []).slice(),
      source_refs: (event.source_refs || []).slice(),
      sources: (event.sources || []).slice(),
      workflow_scene_ids: normalizeMemorySceneIds(event.workflow_scene_ids || []),
      image_paths: (event.image_paths || []).slice(),
      todo: this.copyTodo(event.todo || this.emptyTodo()),
      keywords: (event.keywords || []).slice(),
      domains: (event.domains || []).slice(),
      entity_mentions: (event.entity_mentions || []).slice(),
      enrichment_method: event.enrichment_method,
      entities: (event.entities || []).slice(),
      profile_domains: (event.profile_domains || []).slice()
    };
    return copied;
  }

  private copyReusableEvent(event: IndexedEvent, relativePath: string, imageReferences: StringArrayMap): IndexedEvent {
    let reused = this.copyEvent(event);
    reused.sources = eventSourceNames(reused.source_refs || [], relativePath);
    reused.image_paths = this.imagePathsForSourceRefs(reused.source_refs || [], imageReferences);
    reused.profile_domains = deriveProfileDomains(reused);
    return reused;
  }

  private eventEnrichInputHash(event: IndexedEvent): string {
    return this.storage.sha256Text(eventEnrichInputFingerprint(event));
  }

  private emptyTodo(): IndexedEventTodo {
    return {
      type: '',
      deadline: '',
      text: '',
      agent_task: ''
    };
  }

  private copyTodo(todo: IndexedEventTodo): IndexedEventTodo {
    let type = normalizeFreeText(todo.type);
    let deadline = isIsoDate(normalizeFreeText(todo.deadline)) ? normalizeFreeText(todo.deadline) : '';
    let text = normalizeFreeText(todo.text);
    let agentTask = normalizeFreeText(todo.agent_task);
    if (type.length === 0 && deadline.length === 0) {
      return this.emptyTodo();
    }
    let copied: IndexedEventTodo = {
      type: type,
      deadline: deadline,
      text: text,
      agent_task: agentTask
    };
    return copied;
  }

  private baseEventsFromState(statePath: string, relativePath: string, imageReferences: StringArrayMap): IndexedEvent[] {
    let state = this.storage.readJson<ConsolidatedState>(statePath, this.emptyConsolidatedState());
    let events: IndexedEvent[] = [];
    if (!state || !Array.isArray(state.records)) {
      return events;
    }
    for (let record of state.records) {
      if (!this.isValidRecord(record)) {
        continue;
      }
      let eventId = `${relativePath}#${record.record_id}`;
      let eventDate = isIsoDate(record.first_seen_date) ? record.first_seen_date : '';
      if (eventDate.length === 0) {
        continue;
      }
      let lastSeenDate = isIsoDate(record.last_seen_date) ? record.last_seen_date : eventDate;
      let event: IndexedEvent = {
        wechat_card: record.wechat_card,
        event_id: eventId,
        source_state_file: relativePath,
        record_id: record.record_id,
        event_date: eventDate,
        last_seen_date: lastSeenDate,
        summary: normalizeFreeText(record.summary || record.normalized_fact),
        normalized_fact: normalizeFreeText(record.normalized_fact),
        tags: stableUnique(record.tags || []),
        source_refs: stableUnique(record.source_refs || []),
        sources: eventSourceNames(record.source_refs || [], relativePath),
        workflow_scene_ids: normalizeMemorySceneIds(stableUniqueNumbers(record.workflow_scene_ids || [])),
        image_paths: this.imagePathsForSourceRefs(record.source_refs || [], imageReferences),
        todo: this.emptyTodo(),
        keywords: [],
        domains: [],
        entity_mentions: [],
        enrichment_method: '',
        entities: [],
        profile_domains: []
      };
      if (isChatCollectionEvent(event)) {
        let contextRefs = record.chat_context_source_refs ? stableUnique(record.chat_context_source_refs)
          .filter((ref: string): boolean => event.source_refs.indexOf(ref) >= 0) : event.source_refs;
        event.chat_context = this.chatContexts.forRefs(contextRefs);
        if (record.chat_context_source_refs && contextRefs.length < event.source_refs.length) {
          event.chat_context.source_refs = contextRefs;
        }
      }
      events.push(event);
    }
    return events;
  }

  private async buildImageReferenceMap(statePaths?: string[], changedPaths?: string[]): Promise<StringArrayMap> {
    let work = new SyncWorkSlice();
    await work.checkpoint();
    this.chatContexts = new ChatCollectionContextIndex();
    let requested = await this.sourceEvidenceReferences(statePaths, work);
    let imageReferences: StringArrayMap = {};
    let pending: PendingImageEvidence[] = [];
    let cachedBatchIds = new Set<string>();
    let runNames = new Set<string>();
    let legacyScan = false;
    let cacheHits = 0;
    for (let relative of Object.keys(requested).sort()) {
      await work.checkpoint();
      let cached = changedPaths !== undefined && changedPaths.indexOf(relative) < 0 ?
        this.storage.readJson<SourceImageEvidence | null>(this.sourceEvidencePath(relative), null) : null;
      let cacheValid = this.validSourceEvidence(cached, relative);
      let cachedRefs = new Set<string>(cacheValid && cached ?
        cached.entries.map((entry: SourceImageEvidenceEntry): string => entry.source_ref) : []);
      if (cacheValid && cached && requested[relative].every((ref: string): boolean => cachedRefs.has(ref))) {
        this.restoreSourceEvidence(cached, imageReferences);
        cached.entries.forEach((entry: SourceImageEvidenceEntry) => { if (entry.batch_id) { cachedBatchIds.add(entry.batch_id); } });
        cacheHits++;
        continue;
      }
      let path = this.storage.join(this.paths.dailyLogRoot, relative);
      if (!this.storage.exists(path)) { continue; }
      let text = this.storage.readText(path, '\u0000EVIDENCE_UNREADABLE\u0000');
      if (text === '\u0000EVIDENCE_UNREADABLE\u0000') { throw new Error('读取截图来源失败，请重试同步'); }
      text = compatibleDailyLogText(text, path, this.paths, this.storage);
      let document = parseDailyLogDocument(text);
      pending.push({ relative: relative, document: document });
      let batches = document.entry_batch_ids || createStringMap();
      parseNumberedEntries(document.body).forEach((entry: NumberedEntry) => {
        let id = normalizeFreeText(batches[String(entry.index)]);
        if (id.startsWith('workflow:')) {
          let run = id.substring('workflow:'.length);
          if (run && run !== '.' && run !== '..' && !/[\\/]/.test(run)) { runNames.add(run); }
          else { throw new Error('截图采集批次路径无效'); }
        } else if (!id && !/^(?:com\.tencent\.mm__wechat_auto_summary__|app-chat__(?:local|cloud)__|com\.huawei\.photos__gallery-analysis__)/
          .test(relative.substring(relative.indexOf('/') + 1))) {
          legacyScan = true;
        }
      });
    }
    // Only legacy logs lack a direct run identity. Preserve their existing
    // conservative text matching once, then persist its result per source file.
    let directRuns = new Set<string>(Array.from(runNames));
    if (legacyScan) { this.storage.listDir(this.paths.workflowRunsRoot).forEach((name: string) => runNames.add(name)); }
    let pendingPaths = new Set<string>(pending.map((item: PendingImageEvidence): string => item.relative));
    let unresolvedRuns = new Set<string>();
    let candidates: ImageReferenceCandidateMap = {};
    for (let runName of Array.from(runNames).sort()) {
      await work.checkpoint();
      let summaryPath = this.storage.join(this.paths.workflowRunsRoot, runName, 'run_summary.json');
      if (!this.storage.exists(summaryPath)) {
        unresolvedRuns.add(runName);
        continue;
      }
      let payload: WorkflowRunEvidence | null = null;
      try {
        payload = await taskpool.execute(readWorkflowRunEvidence, summaryPath) as WorkflowRunEvidence | null;
      } catch (e) {
        if (directRuns.has(runName)) { throw new Error('任务运行记录无法读取，请重试同步'); }
        // Legacy discovery is best effort, as before; raw records are untouched.
      }
      if (payload === null) {
        unresolvedRuns.add(runName);
        continue;
      }
      let steps = payload.steps;
      let stepKeys = Object.keys(steps);
      let screenshots = await this.workflowScreenshotReferences(runName, steps, stepKeys, work);
      for (let stepKey of stepKeys) {
        await work.checkpoint();
        let step = steps[stepKey];
        let outputValue = step['output'];
        if (!outputValue || typeof outputValue !== 'object') {
          continue;
        }
        let output = outputValue as JsonMap;
        if (normalizeFreeText(output['tool_name']) !== 'vlm_qa' || normalizeFreeText(output['mode']) !== 'summary') {
          continue;
        }
        let logRelative = this.pathAfterDirectory(output['daily_log_path'], 'daily-log');
        let summary = this.summaryOutputText(output);
        if (!pendingPaths.has(logRelative) || summary.length === 0) {
          continue;
        }
        let imagePath = this.workflowImageReferenceForToolOutput(output, runName, stepKey, steps, stepKeys, screenshots);
        if (!candidates[logRelative]) {
          candidates[logRelative] = [];
        }
        candidates[logRelative].push({
          batch_id: 'workflow:' + runName,
          order: this.stepOrder(stepKey, stepKeys),
          summary: summary,
          image_path: imagePath,
          used: false
        });
      }
    }

    for (let item of pending) {
      await work.checkpoint();
      let relative = item.relative;
      let available = candidates[relative] || [];
      let document = item.document;
      let chat = memorySceneLabel(workflowSceneIdFromMetadata(document.workflow_metadata)) === '聊天';
      let entryBatches = document.entry_batch_ids;
      let batchMap: StringMap = entryBatches || createStringMap();
      let runId = normalizeFreeText(document.workflow_metadata['run_id']);
      let evidence: SourceImageEvidence = { schema: SOURCE_IMAGE_EVIDENCE_SCHEMA, summary_match_policy: SUMMARY_IMAGE_MATCH_POLICY, source_path: relative,
        resolved_runs: !Object.keys(batchMap).some((key: string): boolean =>
          unresolvedRuns.has(normalizeFreeText(batchMap[key]).replace(/^workflow:/, ''))), entries: [] };
      let entries = parseNumberedEntries(document.body);
      let seenIds = new Set<number>();
      let ambiguousIds = new Set<number>();
      for (let entry of entries) {
        if (seenIds.has(entry.index)) { ambiguousIds.add(entry.index); }
        seenIds.add(entry.index);
      }
      // Legacy references keep their already published evidence. Correctness
      // for new entries comes from unique IDs, not rewriting old associations.
      let legacy = ambiguousIds.size > 0 ?
        this.storage.readJson<SourceImageEvidence | null>(this.sourceEvidencePath(relative), null) : null;
      let legacyValid = this.validSourceEvidence(legacy, relative);
      let retainedRefs = new Set<string>();
      for (let entry of entries) {
        await work.checkpoint();
        if (ambiguousIds.has(entry.index)) {
          let ref = relative + '#' + entry.index;
          if (retainedRefs.has(ref)) { continue; }
          retainedRefs.add(ref);
          let retained = legacyValid && legacy ? legacy.entries.filter((item: SourceImageEvidenceEntry): boolean => item.source_ref === ref) : [];
          if (retained.length === 0) { evidence.resolved_runs = false; }
          for (let old of retained) {
            if (old.image_paths.length > 0) { imageReferences[ref] = old.image_paths.slice(); }
            if (old.batch_id) { this.chatContexts.add(old.batch_id, ref, old.text, old.image_paths, old.order); }
            evidence.entries.push(old);
          }
          continue;
        }
        let entryText = normalizeFreeText(entry.text);
        let ref = relative + '#' + entry.index;
        let batchId = chat && entryBatches ? normalizeFreeText(entryBatches[String(entry.index)]) : '';
        if (chat && runId) { batchId = 'wechat:' + runId; }
        let order = entry.index;
        let matches = available.filter((candidate: ImageReferenceCandidate): boolean =>
          !candidate.used && this.summaryTextsMatch(candidate.summary, entryText) && (!batchId || candidate.batch_id === batchId));
        let possibleBatches = stableUnique(matches.map((candidate: ImageReferenceCandidate): string => candidate.batch_id));
        // Identical legacy text in separate runs cannot establish a batch identity.
        if (matches.length > 0 && (!chat || batchId.length > 0 || possibleBatches.length === 1)) {
          let candidate = matches[0];
          candidate.used = true;
          if (candidate.image_path) { imageReferences[ref] = [candidate.image_path]; }
          if (chat && !batchId) { batchId = candidate.batch_id; order = candidate.order; }
        }
        if (chat && batchId) { this.chatContexts.add(batchId, ref, entry.text, imageReferences[ref] || [], order); }
        evidence.entries.push({ source_ref: ref, batch_id: chat ? batchId : '', order: order,
          text: chat ? entry.text : '', image_paths: (imageReferences[ref] || []).slice() });
      }
      this.storage.writeJsonAtomic(this.sourceEvidencePath(relative), evidence);
    }
    // A collection can span source files. Restore only those batch documents,
    // after current pages, so old text never overwrites edited current evidence.
    if (changedPaths !== undefined) {
      let excludedSources = stableUnique(changedPaths.concat(Array.from(pendingPaths)));
      for (let batch of this.chatContexts.all()) {
        await work.checkpoint();
        let persisted = this.storage.readJson<ChatCollectionBatch | null>(this.chatBatchPath(batch.batch_id), null);
        if (this.validPersistedChatBatch(persisted, batch.batch_id) && persisted) {
          this.chatContexts.restore(persisted, excludedSources);
        } else if (cachedBatchIds.has(batch.batch_id)) { throw new Error('聊天批次缓存不完整，请进行完整检查'); }
      }
    }
    for (let batch of this.chatContexts.all()) {
      await work.checkpoint();
      this.storage.writeJsonAtomic(this.chatBatchPath(batch.batch_id), batch);
    }
    dataManagerInfo('SYNC_IMAGE_EVIDENCE sources=' + Object.keys(requested).length + ' cached=' + cacheHits +
      ' rawLogs=' + pending.length + ' runs=' + runNames.size + ' legacyScan=' + legacyScan);
    return imageReferences;
  }

  private async sourceEvidenceReferences(statePaths: string[] | undefined, work: SyncWorkSlice): Promise<StringArrayMap> {
    let requested: StringArrayMap = {};
    if (statePaths !== undefined) {
      for (let path of statePaths) {
        await work.checkpoint();
        let state = this.storage.readJson<ConsolidatedState>(path, this.emptyConsolidatedState());
        (state.records || []).forEach((record: AggregatedRecord) => (record.source_refs || []).forEach((ref: string) => {
          let match = /^(\d{4}-\d{2}-\d{2}\/[^/\\]+\.md)#\d+$/.exec(ref);
          if (!match) { return; }
          let relative = match[1];
          if (!requested[relative]) { requested[relative] = []; }
          if (requested[relative].indexOf(ref) < 0) { requested[relative].push(ref); }
        }));
      }
    } else {
      this.storage.listDir(this.paths.dailyLogRoot).filter((day: string): boolean => /^\d{4}-\d{2}-\d{2}$/.test(day))
        .forEach((day: string) => this.storage.listDir(this.storage.join(this.paths.dailyLogRoot, day))
          .filter((file: string): boolean => file.endsWith('.md')).forEach((file: string) => { requested[day + '/' + file] = []; }));
    }
    return requested;
  }

  private sourceEvidencePath(relative: string): string {
    return this.storage.join(this.paths.indexesRoot, 'source-evidence', this.storage.sha256Text(relative) + '.json');
  }

  private validSourceEvidence(value: SourceImageEvidence | null, relative: string): boolean {
    return value !== null && value.schema === SOURCE_IMAGE_EVIDENCE_SCHEMA && value.source_path === relative && value.resolved_runs === true &&
      Array.isArray(value.entries) && value.entries.every((entry: SourceImageEvidenceEntry): boolean => entry !== null && entry !== undefined &&
        typeof entry.source_ref === 'string' && entry.source_ref.startsWith(relative + '#') &&
        typeof entry.batch_id === 'string' && typeof entry.text === 'string' && typeof entry.order === 'number' &&
        Array.isArray(entry.image_paths) && entry.image_paths.every((path: string): boolean => typeof path === 'string')) &&
      (value.summary_match_policy === SUMMARY_IMAGE_MATCH_POLICY || !value.entries.some((entry: SourceImageEvidenceEntry): boolean =>
        entry.batch_id.startsWith('workflow:') && entry.image_paths.length === 0));
  }

  private validPersistedChatBatch(value: ChatCollectionBatch | null, id: string): boolean {
    return value !== null && value.batch_id === id && typeof value.complete === 'boolean' && Array.isArray(value.entries) &&
      value.entries.every((entry: ChatCollectionEntry): boolean => entry !== null && entry !== undefined &&
        typeof entry.source_ref === 'string' && typeof entry.text === 'string' &&
        typeof entry.order === 'number' && Array.isArray(entry.image_paths) &&
        entry.image_paths.every((path: string): boolean => typeof path === 'string'));
  }

  private restoreSourceEvidence(value: SourceImageEvidence, imageReferences: StringArrayMap): void {
    value.entries.forEach((entry: SourceImageEvidenceEntry) => {
      if (entry.image_paths.length > 0) { imageReferences[entry.source_ref] = entry.image_paths.slice(); }
      if (entry.batch_id) { this.chatContexts.add(entry.batch_id, entry.source_ref, entry.text, entry.image_paths, entry.order); }
    });
  }

  private chatBatchPath(batchId: string): string {
    return this.storage.join(this.paths.indexesRoot, 'chat-context', this.storage.sha256Text(batchId) + '.json');
  }

  loadChatContextBatches(events: IndexedEvent[]): ChatCollectionBatch[] {
    this.ensureCommitted();
    let ids: string[] = [];
    events.forEach((event: IndexedEvent) => { if (event.chat_context) { ids = ids.concat(event.chat_context.batch_ids); } });
    return stableUnique(ids).map((id: string): ChatCollectionBatch =>
      this.storage.readJson<ChatCollectionBatch>(this.chatBatchPath(id), { batch_id: id, entries: [], complete: false }));
  }

  private workflowImageReferenceForToolOutput(output: JsonMap, runName: string, stepKey: string,
    steps: Record<string, JsonMap>, stepKeys: string[], screenshots: WorkflowScreenshotReference[]): string {
    let directImage = this.workflowImageRelativePath(output['image'], runName);
    if (directImage.length > 0) {
      return directImage;
    }
    let directImagePath = this.workflowImageRelativePath(output['image_path'], runName);
    if (directImagePath.length > 0) {
      return directImagePath;
    }
    return this.nearestScreenshotImageReference(stepKey, steps, stepKeys, screenshots);
  }

  private pathAfterDirectory(value: Object | string | number | boolean | null | undefined, directoryName: string): string {
    let normalized = normalizeFreeText(value).replace(/\\/g, '/');
    if (normalized.length === 0) {
      return '';
    }
    let parts = normalized.split('/').filter((part: string) => part.length > 0);
    let position = -1;
    for (let index = 0; index < parts.length; index++) {
      if (parts[index] === directoryName) {
        position = index;
      }
    }
    if (position < 0 || position >= parts.length - 1) {
      return '';
    }
    return parts.slice(position + 1).join('/');
  }

  private workflowImageRelativePath(value: Object | string | number | boolean | null | undefined, runName: string): string {
    let pathText = normalizeFreeText(value).replace(/\\/g, '/');
    if (pathText.length === 0) {
      return '';
    }
    let marker = '/' + runName + '/';
    if (pathText.indexOf(marker) >= 0) {
      let relative = 'runs/' + runName + '/' + pathText.split(marker)[1];
      return this.storage.exists(this.paths.fromDataManagerRelative(relative)) ? relative : '';
    }
    let workflowMarker = '/workflows/';
    if (pathText.indexOf(workflowMarker) >= 0) {
      let relative = pathText.split(workflowMarker)[1];
      return this.storage.exists(this.paths.fromDataManagerRelative(relative)) ? relative : '';
    }
    return '';
  }

  private async workflowScreenshotReferences(runName: string, steps: Record<string, JsonMap>,
    stepKeys: string[], work: SyncWorkSlice): Promise<WorkflowScreenshotReference[]> {
    let screenshots: WorkflowScreenshotReference[] = [];
    for (let index = 0; index < stepKeys.length; index++) {
      await work.checkpoint();
      let key = stepKeys[index];
      let step = steps[key];
      let output = this.stepOutputMap(step);
      if (output === null) { continue; }
      let reference = this.screenshotImageReference(runName, key, output);
      if (!reference) { continue; }
      screenshots.push({ key: key, reference: reference, started: this.stepTime(step, 'started_at'),
        finished: this.stepTime(step, 'finished_at'), order: index, scope: this.stepScope(key) });
    }
    return screenshots;
  }

  private nearestScreenshotImageReference(toolStepKey: string,
    steps: Record<string, JsonMap>, stepKeys: string[], screenshots: WorkflowScreenshotReference[]): string {
    let toolStep = steps[toolStepKey];
    let toolStarted = this.stepTime(toolStep, 'started_at');
    let toolOrder = this.stepOrder(toolStepKey, stepKeys);
    let toolScope = this.stepScope(toolStepKey);
    let bestReference = '';
    let bestSameScope = false;
    let bestScore = -1;
    for (let candidate of screenshots) {
      if (candidate.key === toolStepKey) { continue; }
      let candidateFinished = candidate.finished;
      let candidateStarted = candidate.started;
      let candidateOrder = candidate.order;
      let beforeTool = false;
      if (toolStarted > 0 && candidateFinished > 0) {
        beforeTool = candidateFinished <= toolStarted;
      } else if (toolStarted > 0 && candidateStarted > 0) {
        beforeTool = candidateStarted <= toolStarted;
      } else {
        beforeTool = candidateOrder < toolOrder;
      }
      if (!beforeTool) {
        continue;
      }
      let sameScope = candidate.scope === toolScope;
      let score = candidateFinished > 0 ? candidateFinished : candidateOrder;
      if (bestReference.length === 0 || (sameScope && !bestSameScope) ||
        (sameScope === bestSameScope && score > bestScore)) {
        bestReference = candidate.reference;
        bestSameScope = sameScope;
        bestScore = score;
      }
    }
    return bestReference;
  }

  private screenshotImageReference(runName: string, stepKey: string, output: JsonMap): string {
    if (normalizeFreeText(output['action']) !== 'screenshot') {
      return '';
    }
    let directImagePath = this.workflowImageRelativePath(output['image_path'], runName);
    if (directImagePath.length > 0) {
      return directImagePath;
    }
    let encoded = output['image_b64'];
    if (typeof encoded === 'string' && encoded.length > 0) {
      return 'runs/' + runName + '/run_summary.json#steps/' + stepKey + '/output/image_b64';
    }
    if (normalizeFreeText(output['image_path']).length > 0) {
      return 'runs/' + runName + '/run_summary.json#steps/' + stepKey + '/output/image_path';
    }
    return '';
  }

  private stepOutputMap(step: JsonMap): JsonMap | null {
    let output = step['output'];
    if (!output || typeof output !== 'object') {
      return null;
    }
    return output as JsonMap;
  }

  private stepTime(step: JsonMap, key: string): number {
    let value = step[key];
    return typeof value === 'number' ? value : 0;
  }

  private stepOrder(stepKey: string, stepKeys: string[]): number {
    for (let index = 0; index < stepKeys.length; index++) {
      if (stepKeys[index] === stepKey) {
        return index;
      }
    }
    return -1;
  }

  private stepScope(stepKey: string): string {
    let index = stepKey.lastIndexOf('.');
    return index > 0 ? stepKey.substring(0, index) : '';
  }

  private summaryOutputText(output: JsonMap): string {
    // response is replaced with the exact committed daily-log text by the
    // workflow runner. structured_output.summary can still contain the model's
    // original text, before date normalization, and cannot be the primary key.
    let response = normalizeFreeText(output['response']);
    if (normalizeFreeText(output['daily_log_path']) && response && response !== 'summary_deferred') { return response; }
    let structured = output['structured_output'];
    if (structured && typeof structured === 'object') {
      let structuredMap = structured as JsonMap;
      let summary = normalizeFreeText(structuredMap['summary']);
      if (summary.length > 0) {
        return summary;
      }
    }
    return response;
  }

  private summaryTextsMatch(left: string, right: string): boolean {
    let leftKeys = this.summaryTextKeys(left);
    let rightKeys = this.summaryTextKeys(right);
    for (let leftKey of leftKeys) {
      for (let rightKey of rightKeys) {
        if (leftKey === rightKey) {
          return true;
        }
      }
    }
    return false;
  }

  private summaryTextKeys(value: Object | string | number | boolean | null | undefined): string[] {
    let raw = normalizeFreeText(value);
    let keys: string[] = [];
    if (raw.length > 0) {
      keys.push(raw);
    }
    let jsonSummary = this.summaryFromJsonText(raw);
    if (jsonSummary.length > 0) {
      keys.push(jsonSummary);
    }
    return stableUnique(keys);
  }

  private summaryFromJsonText(raw: string): string {
    let text = raw.trim();
    if (text.length === 0) {
      return '';
    }
    let block = text.match(/```(?:json)?\s*([\s\S]*?)\s*```/i);
    if (block && block.length > 1) {
      text = block[1].trim();
    }
    text = text.replace(/^```(?:json)?\s*/i, '');
    text = text.replace(/\s*```$/, '');
    let start = text.indexOf('{');
    let end = text.lastIndexOf('}');
    if (start >= 0 && end > start) {
      text = text.substring(start, end + 1);
    }
    try {
      let parsed = ArkJSON.parse(text) as JsonMap;
      if (parsed && typeof parsed === 'object') {
        return normalizeFreeText(parsed['summary']);
      }
    } catch (e) {
    }
    return '';
  }

  private imagePathsForSourceRefs(sourceRefs: string[], imageReferences: StringArrayMap): string[] {
    let paths: string[] = [];
    sourceRefs.forEach((sourceRef: string) => {
      paths = paths.concat(imageReferences[sourceRef] || []);
    });
    paths = paths.concat(GalleryMemorySync.imageRefsForSourceRefs(this.paths.filesDir, this.paths.dailyLogRoot, sourceRefs));
    return stableUnique(paths);
  }

  private isValidRecord(record: AggregatedRecord): boolean {
    return record && typeof record.record_id === 'number' &&
      normalizeFreeText(record.summary || record.normalized_fact).length > 0 &&
      normalizeFreeText(record.normalized_fact).length > 0;
  }

  private async enrichWithCheckpoint(events: IndexedEvent[], config: DataManagerModelConfig,
    progress?: DataManagerProgressCallback, source: string = ''): Promise<IndexedEvent[]> {
    if (!config.enabled || events.length === 0) { return await this.modelClient.enrichEvents(events, config); }
    let directory = this.storage.join(this.paths.consolidationRoot, 'sync-cache', 'events');
    let hashes: StringMap = {}; let failureHashes: StringMap = {}; let ready: EventMap = {}; let pending: IndexedEvent[] = [];
    let policy = 'event-checkpoint-v1:' + ArkJSON.stringify(this.currentEnrichment(config));
    let chatBatches = this.chatContexts.all();
    events.forEach((event: IndexedEvent) => {
      let hash = this.storage.sha256Text(policy + ':' + ArkJSON.stringify(event)); hashes[event.event_id] = hash;
      let failureInput = isChatCollectionEvent(event) ? 'chat-event-failure-v2:' + eventEnrichInputFingerprint(event) :
        ArkJSON.stringify(buildEnrichPromptPreview([event], chatBatches));
      let failureHash = this.storage.sha256Text('event-failure-v1:' + policy + ':' + this.storage.sha256Text(config.apiKey) + ':' + failureInput);
      failureHashes[event.event_id] = failureHash;
      let receipt = this.storage.readJson<EventCheckpoint | null>(
        this.storage.join(directory, this.storage.sha256Text(event.event_id) + '.json'), null);
      if (receipt && receipt.hash === hash && receipt.event && receipt.event.event_id === event.event_id &&
        isModelEnrichmentMethod(receipt.event.enrichment_method) && receipt.eventHash === this.storage.sha256Text(ArkJSON.stringify(receipt.event))) {
        ready[event.event_id] = receipt.event;
        return;
      }
      let failed = this.storage.readJson<EventFailureCheckpoint | null>(this.eventFailurePath(event.event_id), null);
      if (failed && failed.hash === failureHash && failed.policy === EVENT_ANALYSIS_POLICY &&
        (failed.attempts || 0) >= EVENT_ANALYSIS_ATTEMPTS) {
        this.failedEventIds.add(event.event_id); return;
      }
      pending.push(event);
    });
    dataManagerInfo('SYNC_ENRICH_PLAN pending=' + pending.length + ' checkpointHits=' + (events.length - pending.length));
    if (pending.length > 0) {
      this.emitProgress(progress, '索引分析', source + '：分析 ' + pending.length + ' 条变化事件，复用 ' +
        (events.length - pending.length) + ' 条检查点', 0, pending.length, 70);
    }
    let saveEvent = (event: IndexedEvent): void => {
      ready[event.event_id] = event;
      if (isModelEnrichmentMethod(event.enrichment_method) && hashes[event.event_id]) {
        let receipt: EventCheckpoint = { hash: hashes[event.event_id], eventHash: this.storage.sha256Text(ArkJSON.stringify(event)), event: event };
        this.storage.writeJsonAtomic(this.storage.join(directory, this.storage.sha256Text(event.event_id) + '.json'), receipt);
      }
    };
    let analyzed = await this.modelClient.enrichEvents(pending, config, {
      onEvent: (event: IndexedEvent): void => { saveEvent(event); },
      onFailure: (event: IndexedEvent, reason: string, detail?: EventAnalysisFailureDetail): void => {
        let failure: EventFailureCheckpoint = { hash: failureHashes[event.event_id], reason: reason, failed_at: nowIsoLocal(),
          policy: EVENT_ANALYSIS_POLICY, code: detail ? detail.code : reason, scope: detail ? detail.scope : 'batch',
          attempts: detail?.attempts || EVENT_ANALYSIS_ATTEMPTS, message: detail?.message };
        this.storage.writeJsonAtomic(this.eventFailurePath(event.event_id), failure);
        this.failedEventIds.add(event.event_id);
        dataManagerWarn('SYNC_EVENT_FAILED event=' + event.event_id + ' reason=' + reason + ' code=' + failure.code +
          ' scope=' + failure.scope + ' attempts=' + failure.attempts + ' automaticRetry=false');
      }
    }, chatBatches);
    analyzed.forEach((event: IndexedEvent) => { if (!ready[event.event_id]) { saveEvent(event); } });
    dataManagerInfo('SYNC_ENRICH pending=' + pending.length + ' checkpointHits=' + (events.length - pending.length));
    return events.filter((event: IndexedEvent): boolean => ready[event.event_id] !== undefined)
      .map((event: IndexedEvent): IndexedEvent => ready[event.event_id]);
  }

  private eventFailurePath(eventId: string): string {
    return this.storage.join(this.paths.consolidationRoot, 'sync-cache', 'events',
      this.storage.sha256Text(eventId) + '.failed.json');
  }

  private pendingFailureSources(manifest: IndexManifest): string[] {
    let sources: SourceManifestMap = manifest.sources;
    if (!sources) { return []; }
    return Object.keys(sources).filter((relative: string): boolean => {
      let source = sources[relative];
      return (source.failed_event_ids || []).length > 0 && source.analysis_policy !== EVENT_ANALYSIS_POLICY;
    });
  }

  private writePostingIndex(kind: string, oldTerms: StringArrayMap, newTerms: StringArrayMap,
    events: EventMap, changed: BooleanMap, incremental: boolean): void {
    let filename = this.storage.join(this.paths.indexesRoot, kind, 'index.json');
    let previous = this.storage.readJson<InvertedDocument | null>(filename, null);
    let postings: StringArrayMap;
    if (incremental && previous && previous.postings) {
      postings = previous.postings;
      let removedTerms = new Set<string>();
      stableUnique(Object.keys(oldTerms).concat(Object.keys(newTerms))).forEach((term: string) => {
        let ids = stableUnique((postings[term] || []).filter((id: string): boolean => !changed[id]).concat(newTerms[term] || [])).sort();
        if (ids.length > 0 || kind === 'workflow-scene' || kind === 'domain') { postings[term] = ids; }
        else { removedTerms.add(term); }
      });
      if (removedTerms.size > 0) {
        let retained: StringArrayMap = {};
        Object.keys(postings).forEach((term: string) => {
          if (!removedTerms.has(term)) { retained[term] = postings[term]; }
        });
        postings = retained;
      }
    } else {
      postings = kind === 'inverted' ? this.buildInvertedDocument(events).postings : kind === 'source' ?
        this.buildSourceDocument(events).postings : kind === 'domain' ? this.buildDomainDocument(events).postings :
          this.buildWorkflowSceneDocument(events).postings;
    }
    let document: InvertedDocument = { postings: postings };
    this.storage.writeJsonAtomic(filename, document);
  }

  private writeMonthDocuments(directory: string, desired: ObjectMap, months: string[]): void {
    Object.keys(desired).forEach((name: string) => this.storage.writeJsonAtomic(this.storage.join(directory, name), desired[name]));
    this.storage.listDir(directory).forEach((name: string) => {
      if (/^\d{4}-\d{2}\.json$/.test(name) && months.indexOf(name.substring(0, 7)) < 0) {
        this.storage.removeFile(this.storage.join(directory, name));
      }
    });
  }

  private writeEventPartitions(events: EventMap): void {
    let partitions: EventGroupMap = {};
    Object.keys(events).forEach((eventId: string) => {
      let event = events[eventId];
      let month = monthKeyFromDate(event.event_date);
      if (month.length === 0) {
        return;
      }
      if (!partitions[month]) {
        partitions[month] = [];
      }
      partitions[month].push(event);
    });
    let desired: ObjectMap = {};
    Object.keys(partitions).sort().forEach((month: string) => {
      if (!this.dirtyMonths[month] && this.storage.exists(this.paths.eventPartitionPath(month))) { return; }
      let monthEvents = partitions[month].sort((left: IndexedEvent, right: IndexedEvent) => {
        if (left.event_date !== right.event_date) {
          return left.event_date.localeCompare(right.event_date);
        }
        return left.event_id.localeCompare(right.event_id);
      });
      let partition: EventPartition = {
        month: month,
        events: monthEvents
      };
      desired[month + '.json'] = partition as Object;
    });
    let partitionIndex: EventPartitionIndex = {
      schema: 'datamanager-event-partition-index-v1',
      generated_at: nowIsoLocal(),
      partition_files: Object.keys(partitions).sort().map((month: string): string => month + '.json')
    };
    // 记录事件分区清单，避免查询阶段因目录枚举失败而读不到刚写入的图库事件。
    desired[EVENT_PARTITION_INDEX_FILE_NAME] = partitionIndex as Object;
    this.writeMonthDocuments(this.storage.join(this.paths.indexesRoot, 'events'), desired, Object.keys(partitions));
  }

  private buildInvertedDocument(events: EventMap): InvertedDocument {
    let postings: StringArrayMap = {};
    Object.keys(events).forEach((eventId: string) => {
      indexTerms(eventSearchText(events[eventId])).forEach((term: string) => {
        if (!postings[term]) {
          postings[term] = [];
        }
        postings[term].push(eventId);
      });
    });
    Object.keys(postings).forEach((term: string) => postings[term] = stableUnique(postings[term]).sort());
    let document: InvertedDocument = {
      postings: postings
    };
    return document;
  }

  private buildSourceDocument(events: EventMap): SourceDocument {
    let postings: StringArrayMap = {};
    Object.keys(events).forEach((eventId: string) => {
      let event = events[eventId];
      indexTerms(sourceSearchText(event)).forEach((term: string) => {
        if (!postings[term]) {
          postings[term] = [];
        }
        postings[term].push(eventId);
      });
    });
    Object.keys(postings).forEach((term: string) => postings[term] = stableUnique(postings[term]).sort());
    let document: SourceDocument = {
      postings: postings
    };
    return document;
  }

  private buildHomeTodoDocument(events: EventMap): HomeTodoDocument {
    let deadlinePostings: StringArrayMap = {};
    let typePostings: StringArrayMap = {};
    let noDeadlineEvents: IndexedEvent[] = [];
    Object.keys(events).forEach((eventId: string) => {
      let event = events[eventId];
      let todo = this.copyTodo(event.todo);
      if (!isHomeTodoIndexCandidate(todo)) {
        return;
      }
      if (todo.type.length > 0) {
        if (!typePostings[todo.type]) {
          typePostings[todo.type] = [];
        }
        typePostings[todo.type].push(eventId);
      }
      if (isIsoDate(todo.deadline)) {
        if (!deadlinePostings[todo.deadline]) {
          deadlinePostings[todo.deadline] = [];
        }
        deadlinePostings[todo.deadline].push(eventId);
      } else {
        noDeadlineEvents.push(event);
      }
    });
    Object.keys(deadlinePostings).forEach((deadline: string) => deadlinePostings[deadline] = stableUnique(deadlinePostings[deadline]).sort());
    Object.keys(typePostings).forEach((type: string) => typePostings[type] = stableUnique(typePostings[type]).sort());
    noDeadlineEvents.sort((left: IndexedEvent, right: IndexedEvent) => {
      if (left.event_date !== right.event_date) {
        return right.event_date.localeCompare(left.event_date);
      }
      return right.event_id.localeCompare(left.event_id);
    });
    let document: HomeTodoDocument = {
      deadline_postings: deadlinePostings,
      no_deadline_event_ids: noDeadlineEvents.map((event: IndexedEvent): string => event.event_id),
      type_postings: typePostings
    };
    return document;
  }

  private buildDomainDocument(events: EventMap): DomainDocument {
    let postings: StringArrayMap = {};
    DOMAIN_KEYS.forEach((domain: string) => postings[domain] = []);
    Object.keys(events).forEach((eventId: string) => {
      let domains = normalizeDomains(events[eventId].domains || []);
      if (domains.length === 0) {
        domains = ['other'];
      }
      domains.forEach((domain: string) => {
        if (!postings[domain]) {
          postings[domain] = [];
        }
        postings[domain].push(eventId);
      });
    });
    Object.keys(postings).forEach((domain: string) => postings[domain] = stableUnique(postings[domain]).sort());
    let document: DomainDocument = {
      postings: postings
    };
    return document;
  }

  private buildWorkflowSceneDocument(events: EventMap): WorkflowSceneDocument {
    let postings: StringArrayMap = {};
    memorySceneConfigs().forEach((scene: WorkflowSceneConfig) => {
      let key = String(scene.sceneId);
      postings[key] = [];
    });
    Object.keys(events).sort().forEach((eventId: string) => {
      let sceneIds = normalizeMemorySceneIds(stableUniqueNumbers(events[eventId].workflow_scene_ids || []));
      sceneIds.forEach((sceneId: number) => {
        let key = String(sceneId);
        if (!postings[key]) {
          postings[key] = [];
        }
        postings[key].push(eventId);
      });
    });
    Object.keys(postings).forEach((sceneId: string) => postings[sceneId] = stableUnique(postings[sceneId]).sort());
    let document: WorkflowSceneDocument = {
      postings: postings
    };
    return document;
  }

  private async buildEntityDocument(events: EventMap, modelConfig: DataManagerModelConfig,
    previousDocument?: EntityDocument, incrementalAllowed?: boolean): Promise<EntityDocument> {
    let catalog = this.buildEntityMentionCatalog(events);
    if (incrementalAllowed && previousDocument) {
      return await this.buildIncrementalEntityDocument(events, catalog, previousDocument, modelConfig);
    }
    return await this.buildFullEntityDocument(events, catalog, modelConfig);
  }

  private buildEntityMentionCatalog(events: EventMap): EntityMentionCatalogByType {
    let mentionsByType = this.emptyEntityMentionCatalog();
    Object.keys(events).sort().forEach((eventId: string) => {
      let event = events[eventId];
      let mentions = normalizeEntityMentions(event.entity_mentions || []);
      event.entity_mentions = mentions;
      mentions.forEach((mention: EntityMention) => {
        let token = this.entityNameToken(mention.name);
        let mentionMap = mentionsByType[mention.type];
        if (token.length === 0 || !mentionMap) {
          return;
        }
        let existing = mentionMap[token];
        if (!existing) {
          mentionMap[token] = {
            type: mention.type,
            name: mention.name,
            aliases: stableUnique(mention.aliases || []),
            event_ids: [eventId]
          };
        } else {
          existing.aliases = this.uniqueEntityNames(existing.aliases.concat(mention.aliases || []));
          existing.event_ids = stableUnique(existing.event_ids.concat([eventId])).sort();
        }
      });
    });
    return mentionsByType;
  }

  private async buildFullEntityDocument(events: EventMap, mentionsByType: EntityMentionCatalogByType,
    modelConfig: DataManagerModelConfig): Promise<EntityDocument> {
    let assignments: StringMap = createStringMap();
    let entities: EntityDefinitionMap = {};
    let stats = this.emptyEntityBuildStats();
    for (let entityType of ENTITY_TYPE_KEYS) {
      let mentionMap = mentionsByType[entityType];
      let tokens = Object.keys(mentionMap).sort();
      if (tokens.length === 0) {
        continue;
      }
      stats.newMentionCount += tokens.length;
      let promptMentions = tokens.map((token: string): EntityMention => this.catalogEntryToMention(mentionMap[token]));
      let sourceDisplay = this.entitySourceDisplay(promptMentions);

      let resolved: EntityMention[] = [];
      if (this.isEntityModelEnabled(modelConfig)) {
        stats.llmCallCount++;
        resolved = await this.modelClient.resolveEntities(entityType, promptMentions, modelConfig);
      }
      resolved.forEach((mention: EntityMention) => {
        let canonicalToken = this.entityNameToken(mention.name);
        if (sourceDisplay[canonicalToken] === undefined) {
          return;
        }
        let coveredTokens = this.coveredEntityTokens(mention, sourceDisplay);
        let key = this.addEntityDefinition(entities, entityType, sourceDisplay[canonicalToken],
          coveredTokens.filter((token: string) => token !== canonicalToken).map((token: string) => sourceDisplay[token]));
        coveredTokens.forEach((token: string) => assignments[this.entityAssignmentKey(entityType, token)] = key);
      });

      tokens.forEach((token: string) => {
        let assignmentKey = this.entityAssignmentKey(entityType, token);
        if (assignments[assignmentKey] === undefined) {
          assignments[assignmentKey] = this.addEntityDefinition(entities, entityType, mentionMap[token].name, []);
        }
      });
    }
    let document = this.finalizeEntityDocument(events, entities, assignments);
    dataManagerInfo(`Entity index built: mode=full, newMentionCount=${stats.newMentionCount}, reusedMentionCount=${stats.reusedMentionCount}, candidateCount=${stats.candidateCount}, llmCallCount=${stats.llmCallCount}`);
    return document;
  }

  private async buildIncrementalEntityDocument(events: EventMap, mentionsByType: EntityMentionCatalogByType,
    previousDocument: EntityDocument, modelConfig: DataManagerModelConfig): Promise<EntityDocument> {
    let entities = this.copyEntityDefinitions(previousDocument);
    let previousAssignments = this.previousEntityAssignments(previousDocument, entities);
    let assignments: StringMap = createStringMap();
    let pendingByType = this.emptyEntityMentionCatalog();
    let stats = this.emptyEntityBuildStats();

    for (let entityType of ENTITY_TYPE_KEYS) {
      let mentionMap = mentionsByType[entityType];
      Object.keys(mentionMap).sort().forEach((token: string) => {
        let entry = mentionMap[token];
        let assignmentKey = this.entityAssignmentKey(entityType, token);
        let reusedKey = previousAssignments[assignmentKey];
        if (reusedKey !== undefined && entities[reusedKey]) {
          assignments[assignmentKey] = reusedKey;
          this.addEntityDefinitionAliases(entities, reusedKey, [entry.name].concat(entry.aliases || []));
          stats.reusedMentionCount++;
          return;
        }
        let exactKey = this.exactEntityKeyForMention(entry, previousAssignments, entities);
        if (exactKey.length > 0) {
          assignments[assignmentKey] = exactKey;
          this.addEntityDefinitionAliases(entities, exactKey, [entry.name].concat(entry.aliases || []));
          stats.reusedMentionCount++;
          return;
        }
        pendingByType[entityType][token] = entry;
      });
    }

    for (let entityType of ENTITY_TYPE_KEYS) {
      let pendingMap = pendingByType[entityType];
      let pendingTokens = Object.keys(pendingMap).sort();
      stats.newMentionCount += pendingTokens.length;
      if (pendingTokens.length > 0) {
        await this.resolvePendingEntityMentions(entityType, pendingMap, entities, assignments, modelConfig, stats);
      }
    }

    let document = this.finalizeEntityDocument(events, entities, assignments);
    dataManagerInfo(`Entity index built: mode=incremental, newMentionCount=${stats.newMentionCount}, reusedMentionCount=${stats.reusedMentionCount}, candidateCount=${stats.candidateCount}, llmCallCount=${stats.llmCallCount}`);
    return document;
  }

  private async resolvePendingEntityMentions(entityType: string, pendingMap: EntityMentionCatalogMap,
    entities: EntityDefinitionMap, assignments: StringMap, modelConfig: DataManagerModelConfig,
    stats: EntityBuildStats): Promise<void> {
    let pendingTokens = Object.keys(pendingMap).sort();
    let chunkSize = 60;
    for (let offset = 0; offset < pendingTokens.length; offset += chunkSize) {
      let chunkTokens = pendingTokens.slice(offset, Math.min(offset + chunkSize, pendingTokens.length));
      let chunkEntries = chunkTokens.map((token: string): EntityMentionCatalogEntry => pendingMap[token]);
      let candidateLimit = pendingTokens.length > chunkSize ? 20 : 30;
      let candidateKeys = this.entityCandidateKeysForPending(entityType, chunkEntries, entities, candidateLimit);
      stats.candidateCount += candidateKeys.length;
      let promptMentions: EntityMention[] = chunkEntries.map((entry: EntityMentionCatalogEntry): EntityMention => this.catalogEntryToMention(entry));
      candidateKeys.forEach((key: string) => {
        let definition = entities[key];
        if (definition) {
          promptMentions.push(this.entityDefinitionPromptMention(definition));
        }
      });
      let sourceDisplay = this.entitySourceDisplay(promptMentions);
      let candidateAssignments = this.deriveEntityAssignmentsFromDefinitionKeys(entities, candidateKeys);
      let pendingSet: BooleanMap = {};
      chunkTokens.forEach((token: string) => pendingSet[this.entityAssignmentKey(entityType, token)] = true);

      let resolved: EntityMention[] = [];
      if (this.isEntityModelEnabled(modelConfig)) {
        stats.llmCallCount++;
        resolved = await this.modelClient.resolveEntities(entityType, promptMentions, modelConfig);
      }
      resolved.forEach((mention: EntityMention) => {
        this.applyIncrementalResolvedEntity(entityType, mention, sourceDisplay, candidateAssignments,
          pendingSet, entities, assignments);
      });
      chunkTokens.forEach((token: string) => {
        let assignmentKey = this.entityAssignmentKey(entityType, token);
        if (assignments[assignmentKey] === undefined) {
          assignments[assignmentKey] = this.addEntityDefinition(entities, entityType, pendingMap[token].name, []);
        }
      });
    }
  }

  private applyIncrementalResolvedEntity(entityType: string, mention: EntityMention, sourceDisplay: StringMap,
    candidateAssignments: StringMap, pendingSet: BooleanMap, entities: EntityDefinitionMap, assignments: StringMap): void {
    let coveredTokens = this.coveredEntityTokens(mention, sourceDisplay);
    let pendingTokens: string[] = [];
    let historicalKeys: string[] = [];
    coveredTokens.forEach((token: string) => {
      let assignmentKey = this.entityAssignmentKey(entityType, token);
      if (pendingSet[assignmentKey]) {
        pendingTokens.push(token);
      }
      let historicalKey = candidateAssignments[assignmentKey];
      if (historicalKey !== undefined && entities[historicalKey]) {
        historicalKeys.push(historicalKey);
      }
    });
    pendingTokens = stableUnique(pendingTokens);
    if (pendingTokens.length === 0) {
      return;
    }
    historicalKeys = stableUnique(historicalKeys);
    let targetKey = historicalKeys.length > 0 ? this.bestHistoricalEntityKey(historicalKeys, entities) : '';
    if (targetKey.length === 0) {
      let canonicalToken = this.pendingCanonicalToken(mention, pendingSet, sourceDisplay, pendingTokens);
      targetKey = this.addEntityDefinition(entities, entityType, sourceDisplay[canonicalToken],
        pendingTokens.filter((token: string) => token !== canonicalToken).map((token: string) => sourceDisplay[token]));
    } else {
      this.addEntityDefinitionAliases(entities, targetKey, pendingTokens.map((token: string) => sourceDisplay[token]));
    }
    pendingTokens.forEach((token: string) => assignments[this.entityAssignmentKey(entityType, token)] = targetKey);
  }

  private finalizeEntityDocument(events: EventMap, entities: EntityDefinitionMap, assignments: StringMap): EntityDocument {
    Object.keys(entities).forEach((key: string) => entities[key].event_ids = []);
    Object.keys(events).sort().forEach((eventId: string) => {
      let event = events[eventId];
      let mentions = normalizeEntityMentions(event.entity_mentions || []);
      let displayKeys: string[] = [];
      mentions.forEach((mention: EntityMention) => {
        let key = assignments[this.entityAssignmentKey(mention.type, this.entityNameToken(mention.name))];
        let existing = key ? entities[key] : undefined;
        if (!existing) {
          return;
        }
        existing.event_ids = stableUnique((existing.event_ids || []).concat([eventId])).sort();
        displayKeys.push(key);
      });
      event.entities = stableUnique(displayKeys);
    });
    let nonEmptyEntities = this.nonEmptyEntityDefinitions(entities);
    let document: EntityDocument = {
      entities: nonEmptyEntities,
      alias_postings: this.buildEntityAliasPostings(nonEmptyEntities),
      mention_assignments: this.nonEmptyEntityAssignments(assignments, nonEmptyEntities)
    };
    return document;
  }

  private emptyEntityMentionCatalog(): EntityMentionCatalogByType {
    let catalog = new Object() as EntityMentionCatalogByType;
    ENTITY_TYPE_KEYS.forEach((type: string) => catalog[type] = new Object() as EntityMentionCatalogMap);
    return catalog;
  }

  private emptyEntityBuildStats(): EntityBuildStats {
    let stats: EntityBuildStats = {
      reusedMentionCount: 0,
      newMentionCount: 0,
      candidateCount: 0,
      llmCallCount: 0
    };
    return stats;
  }

  private isEntityModelEnabled(modelConfig: DataManagerModelConfig): boolean {
    return modelConfig.enabled && modelConfig.baseUrl.trim().length > 0;
  }

  private catalogEntryToMention(entry: EntityMentionCatalogEntry): EntityMention {
    let mention: EntityMention = {
      type: entry.type,
      name: entry.name,
      aliases: (entry.aliases || []).slice()
    };
    return mention;
  }

  private entityDefinitionPromptMention(definition: EntityDefinition): EntityMention {
    let mention: EntityMention = {
      type: definition.type,
      name: definition.name,
      aliases: (definition.aliases || []).slice(0, 8)
    };
    return mention;
  }

  private entitySourceDisplay(mentions: EntityMention[]): StringMap {
    let sourceDisplay: StringMap = createStringMap();
    mentions.forEach((mention: EntityMention) => {
      [mention.name].concat(mention.aliases || []).forEach((name: string) => {
        let token = this.entityNameToken(name);
        if (token.length > 0 && sourceDisplay[token] === undefined) {
          sourceDisplay[token] = normalizeEntityName(name);
        }
      });
    });
    return sourceDisplay;
  }

  private coveredEntityTokens(mention: EntityMention, sourceDisplay: StringMap): string[] {
    let tokens: string[] = [];
    [mention.name].concat(mention.aliases || []).forEach((name: string) => {
      let token = this.entityNameToken(name);
      if (token.length > 0 && sourceDisplay[token] !== undefined) {
        tokens.push(token);
      }
    });
    return stableUnique(tokens);
  }

  private copyEntityDefinitions(document: EntityDocument): EntityDefinitionMap {
    let result: EntityDefinitionMap = {};
    let source = document.entities || {};
    Object.keys(source).sort().forEach((key: string) => {
      let definition = source[key];
      let entityType = normalizeFreeText(definition.type).toLowerCase();
      let name = normalizeEntityName(definition.name);
      if (ENTITY_TYPE_KEYS.indexOf(entityType) < 0 || name.length === 0 || key.length === 0) {
        return;
      }
      let copied: EntityDefinition = {
        type: entityType,
        name: name,
        aliases: this.uniqueEntityNames(definition.aliases || []),
        event_ids: stableUnique(definition.event_ids || []).sort()
      };
      result[key] = copied;
    });
    return result;
  }

  private previousEntityAssignments(document: EntityDocument, entities: EntityDefinitionMap): StringMap {
    let result: StringMap = createStringMap();
    let rawAssignments = document.mention_assignments;
    if (rawAssignments && !Array.isArray(rawAssignments)) {
      let currentAssignments: StringMap = rawAssignments;
      Object.keys(currentAssignments).sort().forEach((assignmentKey: string) => {
        let entityKey = currentAssignments[assignmentKey];
        if (this.isValidEntityAssignmentKey(assignmentKey) && entityKey !== undefined && entities[entityKey]) {
          result[assignmentKey] = entityKey;
        }
      });
    }
    let derived = this.deriveEntityAssignmentsFromDefinitions(entities);
    Object.keys(derived).sort().forEach((assignmentKey: string) => {
      if (result[assignmentKey] === undefined) {
        result[assignmentKey] = derived[assignmentKey];
      }
    });
    return result;
  }

  private deriveEntityAssignmentsFromDefinitions(definitions: EntityDefinitionMap): StringMap {
    return this.deriveEntityAssignmentsFromDefinitionKeys(definitions, Object.keys(definitions).sort());
  }

  private deriveEntityAssignmentsFromDefinitionKeys(definitions: EntityDefinitionMap, keys: string[]): StringMap {
    let assignments: StringMap = createStringMap();
    let conflicts: BooleanMap = {};
    keys.forEach((key: string) => {
      let definition = definitions[key];
      if (!definition) {
        return;
      }
      this.entityDefinitionTokens(definition).forEach((token: string) => {
        let assignmentKey = this.entityAssignmentKey(definition.type, token);
        let existing = assignments[assignmentKey];
        if (existing === undefined) {
          assignments[assignmentKey] = key;
        } else if (existing !== key) {
          conflicts[assignmentKey] = true;
        }
      });
    });
    let filtered: StringMap = createStringMap();
    Object.keys(assignments).sort().forEach((assignmentKey: string) => {
      if (!conflicts[assignmentKey]) {
        filtered[assignmentKey] = assignments[assignmentKey];
      }
    });
    return filtered;
  }

  private exactEntityKeyForMention(entry: EntityMentionCatalogEntry, assignments: StringMap,
    entities: EntityDefinitionMap): string {
    let tokens = this.entityMentionTokens(entry);
    for (let token of tokens) {
      let key = assignments[this.entityAssignmentKey(entry.type, token)];
      if (key !== undefined && entities[key]) {
        return key;
      }
    }
    return '';
  }

  private entityCandidateKeysForPending(entityType: string, entries: EntityMentionCatalogEntry[],
    entities: EntityDefinitionMap, limit: number): string[] {
    let pendingTokens: string[] = [];
    entries.forEach((entry: EntityMentionCatalogEntry) => pendingTokens = stableUnique(pendingTokens.concat(this.entityMentionTokens(entry))));
    let scores: Record<string, EntityCandidateScore> = {};
    Object.keys(entities).sort().forEach((key: string) => {
      let definition = entities[key];
      if (!definition || definition.type !== entityType) {
        return;
      }
      let bestScore = 0;
      let definitionTokens = this.entityDefinitionTokens(definition);
      pendingTokens.forEach((pendingToken: string) => {
        definitionTokens.forEach((definitionToken: string) => {
          bestScore = Math.max(bestScore, this.entityTokenRelationScore(pendingToken, definitionToken));
        });
      });
      if (bestScore > 0) {
        let score: EntityCandidateScore = {
          key: key,
          score: bestScore,
          eventCount: (definition.event_ids || []).length
        };
        scores[key] = score;
      }
    });
    return Object.keys(scores).sort((leftKey: string, rightKey: string): number => {
      let left = scores[leftKey];
      let right = scores[rightKey];
      if (left.score !== right.score) {
        return right.score - left.score;
      }
      if (left.eventCount !== right.eventCount) {
        return right.eventCount - left.eventCount;
      }
      return left.key.localeCompare(right.key);
    }).slice(0, limit);
  }

  private entityTokenRelationScore(left: string, right: string): number {
    if (left.length === 0 || right.length === 0) {
      return 0;
    }
    if (left === right) {
      return 100;
    }
    if (left.length < 2 || right.length < 2) {
      return 0;
    }
    if (left.startsWith(right) || right.startsWith(left)) {
      return 70;
    }
    if (left.indexOf(right) >= 0 || right.indexOf(left) >= 0) {
      return 50;
    }
    return 0;
  }

  private entityMentionTokens(entry: EntityMentionCatalogEntry): string[] {
    let tokens: string[] = [];
    [entry.name].concat(entry.aliases || []).forEach((name: string) => {
      let token = this.entityNameToken(name);
      if (token.length > 0) {
        tokens.push(token);
      }
    });
    return stableUnique(tokens);
  }

  private entityDefinitionTokens(definition: EntityDefinition): string[] {
    let tokens: string[] = [];
    [definition.name].concat(definition.aliases || []).forEach((name: string) => {
      let token = this.entityNameToken(name);
      if (token.length > 0) {
        tokens.push(token);
      }
    });
    return stableUnique(tokens);
  }

  private bestHistoricalEntityKey(keys: string[], entities: EntityDefinitionMap): string {
    let sorted = keys.slice().sort((leftKey: string, rightKey: string): number => {
      let left = entities[leftKey];
      let right = entities[rightKey];
      let leftCount = left ? (left.event_ids || []).length : 0;
      let rightCount = right ? (right.event_ids || []).length : 0;
      if (leftCount !== rightCount) {
        return rightCount - leftCount;
      }
      return leftKey.localeCompare(rightKey);
    });
    return sorted.length > 0 ? sorted[0] : '';
  }

  private pendingCanonicalToken(mention: EntityMention, pendingSet: BooleanMap, sourceDisplay: StringMap,
    pendingTokens: string[]): string {
    let canonicalToken = this.entityNameToken(mention.name);
    if (sourceDisplay[canonicalToken] !== undefined && pendingSet[this.entityAssignmentKey(mention.type, canonicalToken)]) {
      return canonicalToken;
    }
    for (let alias of mention.aliases || []) {
      let aliasToken = this.entityNameToken(alias);
      if (sourceDisplay[aliasToken] !== undefined && pendingSet[this.entityAssignmentKey(mention.type, aliasToken)]) {
        return aliasToken;
      }
    }
    return pendingTokens[0];
  }

  private addEntityDefinitionAliases(definitions: EntityDefinitionMap, key: string, aliases: string[]): void {
    let existing = definitions[key];
    if (!existing) {
      return;
    }
    existing.aliases = this.uniqueEntityNames((existing.aliases || []).concat(aliases))
      .filter((alias: string) => this.entityNameToken(alias) !== this.entityNameToken(existing.name));
  }

  private buildEntityAliasPostings(entities: EntityDefinitionMap): StringArrayMap {
    let aliasPostings: StringArrayMap = {};
    Object.keys(entities).sort().forEach((key: string) => {
      let definition = entities[key];
      [definition.name].concat(definition.aliases || []).forEach((name: string) => {
        let lookup = entityLookupKey(definition.type, name);
        if (!aliasPostings[lookup]) {
          aliasPostings[lookup] = [];
        }
        aliasPostings[lookup].push(key);
      });
    });
    Object.keys(aliasPostings).forEach((key: string) => aliasPostings[key] = stableUnique(aliasPostings[key]).sort());
    return aliasPostings;
  }

  private nonEmptyEntityAssignments(assignments: StringMap, entities: EntityDefinitionMap): StringMap {
    let result: StringMap = createStringMap();
    Object.keys(assignments).sort().forEach((assignmentKey: string) => {
      let entityKey = assignments[assignmentKey];
      if (this.isValidEntityAssignmentKey(assignmentKey) && entityKey !== undefined && entities[entityKey]) {
        result[assignmentKey] = entityKey;
      }
    });
    return result;
  }

  private entityAssignmentKey(entityType: string, token: string): string {
    return entityType + '\n' + token;
  }

  private isValidEntityAssignmentKey(value: string): boolean {
    let parts = value.split('\n');
    return parts.length === 2 && ENTITY_TYPE_KEYS.indexOf(parts[0]) >= 0 && parts[1].length > 0;
  }

  private addEntityDefinition(definitions: EntityDefinitionMap, entityType: string, name: string, aliases: string[]): string {
    let key = entityDisplayKey(entityType, name);
    let existing = definitions[key];
    if (!existing) {
      existing = {
        type: entityType,
        name: normalizeEntityName(name),
        aliases: [],
        event_ids: []
      };
      definitions[key] = existing;
    }
    existing.aliases = this.uniqueEntityNames((existing.aliases || []).concat(aliases))
      .filter((alias: string) => this.entityNameToken(alias) !== this.entityNameToken(existing.name));
    return key;
  }

  private nonEmptyEntityDefinitions(definitions: EntityDefinitionMap): EntityDefinitionMap {
    let result: EntityDefinitionMap = {};
    Object.keys(definitions).sort().forEach((key: string) => {
      if ((definitions[key].event_ids || []).length > 0) {
        result[key] = definitions[key];
      }
    });
    return result;
  }

  private uniqueEntityNames(values: string[]): string[] {
    let result: string[] = [];
    let seen: BooleanMap = {};
    values.forEach((value: string) => {
      let name = normalizeEntityName(value);
      let token = this.entityNameToken(name);
      if (name.length > 0 && token.length > 0 && !seen[token]) {
        seen[token] = true;
        result.push(name);
      }
    });
    return result;
  }

  private entityNameToken(value: string): string {
    return normalizeLookupText(normalizeEntityName(value));
  }

  private writeTemporalDocuments(events: EventMap): void {
    let monthGroups: EventGroupMap = {};
    Object.keys(events).forEach((eventId: string) => {
      let event = events[eventId];
      let month = monthKeyFromDate(event.event_date);
      if (month.length === 0) {
        return;
      }
      if (!monthGroups[month]) {
        monthGroups[month] = [];
      }
      monthGroups[month].push(event);
    });
    let desired: ObjectMap = {};
    for (let month of Object.keys(monthGroups).sort()) {
      if (!this.dirtyMonths[month] && this.storage.exists(this.paths.temporalPath(month))) { continue; }
      let monthEvents = monthGroups[month].sort((left: IndexedEvent, right: IndexedEvent) => {
        if (left.event_date !== right.event_date) {
          return left.event_date.localeCompare(right.event_date);
        }
        return left.event_id.localeCompare(right.event_id);
      });
      let dayMap: EventGroupMap = {};
      monthEvents.forEach((event: IndexedEvent) => {
        if (!dayMap[event.event_date]) {
          dayMap[event.event_date] = [];
        }
        dayMap[event.event_date].push(event);
      });
      let dayNodes: TemporalDayNode[] = [];
      for (let day of Object.keys(dayMap).sort()) {
        let dayEvents = dayMap[day];
        let dayNode: TemporalDayNode = {
          date: day,
          event_ids: dayEvents.map((event: IndexedEvent) => event.event_id)
        };
        dayNodes.push(dayNode);
      }
      let weekMap: TemporalDayMap = {};
      dayNodes.forEach((node: TemporalDayNode) => {
        let day = node.date;
        let week = this.weekGroupKey(day);
        if (!weekMap[week]) {
          weekMap[week] = [];
        }
        weekMap[week].push(node);
      });
      let weekNodes: TemporalWeekNode[] = [];
      for (let week of Object.keys(weekMap).sort()) {
        let days = weekMap[week];
        let eventIds: string[] = [];
        days.forEach((node: TemporalDayNode) => {
          eventIds = eventIds.concat(node.event_ids || []);
        });
        let weekNode: TemporalWeekNode = {
          week_id: week,
          start_date: this.weekStartDate(week, month),
          end_date: this.weekEndDate(week, month),
          event_ids: stableUnique(eventIds),
          days: days
        };
        weekNodes.push(weekNode);
      }
      let temporalDocument: TemporalDocument = {
        month: month,
        event_ids: monthEvents.map((event: IndexedEvent) => event.event_id),
        weeks: weekNodes
      };
      desired[month + '.json'] = temporalDocument as Object;
    }
    this.writeMonthDocuments(this.storage.join(this.paths.indexesRoot, 'temporal'), desired, Object.keys(monthGroups));
  }

  private loadTemporalDocuments(): TemporalDocumentMap {
    let result: TemporalDocumentMap = new Object() as TemporalDocumentMap;
    let temporalDir = this.storage.join(this.paths.indexesRoot, 'temporal');
    this.storage.listDir(temporalDir)
      .filter((name: string) => name.endsWith('.json'))
      .forEach((name: string) => {
        let document = this.storage.readJson<TemporalDocument>(this.storage.join(temporalDir, name), this.emptyTemporalDocument());
        if (document && document.month.length > 0) {
          result[document.month] = document;
        }
      });
    return result;
  }

  private async buildProfileDocument(events: EventMap, modelConfig: DataManagerModelConfig, reuseAllowed: boolean, progress?: DataManagerProgressCallback): Promise<ProfileState> {
    let byDomain: EventGroupMap = {};
    let profileDomains = this.profileDomainKeys();
    profileDomains.forEach((domain: string) => byDomain[domain] = []);
    calendarProfileEvents(Object.keys(events).map((id: string) => events[id]), Date.now()).forEach((event: IndexedEvent) => {
      // 个人信息只供按需查询，避免自动进入每轮云端聊天携带的画像摘要及碰一碰分享。
      if ((event.workflow_scene_ids || []).indexOf(PERSONAL_INFO_MEMORY_SCENE_ID) >= 0) {
        return;
      }
      let domains = normalizeDomains(event.profile_domains || event.domains || [])
        .filter((domain: string): boolean => domain !== 'other');
      domains.forEach((domain: string) => {
        if (!byDomain[domain]) {
          byDomain[domain] = [];
        }
        byDomain[domain].push(event);
      });
    });
    let previous = this.loadProfileState();
    let domainsState: ProfileDomainMap = {};
    let domainIndex = 0;
    for (let domain of profileDomains) {
      this.emitProgress(progress, '生成画像', `检查${displayDomainName(domain)}画像`, domainIndex, profileDomains.length,
        85 + Math.round(domainIndex * 10 / Math.max(1, profileDomains.length)));
      let domainEvents = byDomain[domain] || [];
      domainEvents.sort((left: IndexedEvent, right: IndexedEvent) => {
        if (left.event_date !== right.event_date) {
          return left.event_date.localeCompare(right.event_date);
        }
        return left.event_id.localeCompare(right.event_id);
      });
      let eventIds = domainEvents.map((event: IndexedEvent) => event.event_id);
      let inputHash = this.profileDomainInputHash(domain, domainEvents, modelConfig);
      let domainState: ProfileDomainState;
      if (domainEvents.length === 0) {
        domainState = {
          domain: domain,
          display_name: DOMAIN_DISPLAY_NAMES[domain] || domain,
          input_hash: inputHash,
          event_ids: [],
          event_count: 0,
          date_range: this.eventDateRange(domainEvents),
          short_summary: '',
          summary: '',
          claims: [],
          generation: 'empty'
        };
      } else {
        let previousDomain = previous.domains && previous.domains[domain] ? previous.domains[domain] : undefined;
        // An unchanged published v1 domain is already a validated result. Lazy
        // migration must not regenerate months of history just to warm v2.
        let legacyHash = this.storage.sha256Text(PROFILE_BLOCK_POLICY + ':' + domain + ':' +
          this.modelClient.profileCacheIdentity(modelConfig) + ':' + ArkJSON.stringify(domainEvents));
        if (reuseAllowed && previousDomain && (previousDomain.input_hash === inputHash || previousDomain.input_hash === legacyHash) &&
          isProfileDomainStateReusable(previousDomain, eventIds.length) &&
          !(modelConfig.enabled && previousDomain.next_rollup_at && previousDomain.next_rollup_at <= Date.now())) {
          domainState = this.copyProfileDomain(previousDomain);
          domainState.input_hash = inputHash;
          domainState.event_ids = eventIds;
          domainState.event_count = eventIds.length;
          domainState.date_range = this.eventDateRange(domainEvents);
          dataManagerInfo(`Profile domain reused: domain=${domain}, events=${eventIds.length}, claims=${domainState.claims.length}`);
        } else {
          let cache = new ProfileBlockCache(this.paths, this.storage, this.modelClient);
          let payload: ProfileModelPayload = await cache.build(domain, domainEvents, modelConfig,
            (value: DataManagerProgress): void => {
              if (progress) {
                progress(createDataManagerProgress('生成画像', displayDomainName(domain) + '：' + value.message,
                  value.current, value.total, 85 + Math.round((domainIndex + value.current / Math.max(1, value.total)) *
                    10 / Math.max(1, profileDomains.length))));
              }
            });
          let claims = this.normalizeProfileClaims(payload.claims, domainEvents, domain);
          domainState = buildProfileDomainStateFromPayload(domain, inputHash, eventIds, domainEvents.length, this.eventDateRange(domainEvents), payload, claims);
          domainState.next_rollup_at = cache.nextDue;
        }
      }
      domainsState[domain] = domainState;
      domainIndex++;
    }
    let profile: ProfileState = {
      calendar_input_hash: new CalendarMemoryStore(this.paths.filesDir).fingerprint(),
      generated_at: nowIsoLocal(),
      event_count: Object.keys(events).length,
      event_date_range: this.eventDateRange(Object.keys(events).map((eventId: string) => events[eventId])),
      domains: domainsState,
      claim_count: 0
    };
    profile.claim_count = this.profileClaimCount(profile);
    return profile;
  }

  private nextProfileRollup(profile: ProfileState): number {
    let next = 0;
    for (let key of Object.keys(profile.domains)) {
      const due = profile.domains[key].next_rollup_at || 0;
      if (due > 0 && (!next || due < next)) { next = due; }
    }
    return next;
  }

  async refreshDueProfileRollups(receipt: IndexCompletion | null, config: DataManagerModelConfig,
    progress?: DataManagerProgressCallback): Promise<boolean> {
    const now = Date.now();
    if (!config.enabled || !receipt || !receipt.profile_next_due || receipt.profile_next_due > now ||
      !this.isCompleteGeneration(receipt.revision, config)) { return false; }

    const profile = this.loadProfileState();
    const pending = Object.keys(profile.domains).filter((key: string): boolean => {
      const due = profile.domains[key].next_rollup_at || 0;
      return due > 0 && due <= now;
    });
    if (pending.length === 0) { return false; }
    let ids: string[] = [];
    for (let key of pending) { ids = ids.concat(profile.domains[key].event_ids); }
    const indexed = this.loadEventsByIds(stableUnique(ids));
    let processed = false;
    for (let key of pending) {
      const domain = profile.domains[key];
      const events = domain.event_ids.filter((id: string): boolean => !!indexed[id])
        .map((id: string): IndexedEvent => indexed[id]);
      // Only maintain checkpoints for the exact facts in this published domain.
      // A changed source belongs to the ordinary incremental index build.
      if (domain.input_hash !== this.profileDomainInputHash(key, events, config)) { continue; }
      const cache = new ProfileBlockCache(this.paths, this.storage, this.modelClient);
      await cache.build(key, events, config, progress);
      domain.next_rollup_at = cache.nextDue;
      processed = true;
    }
    const current = this.completion();
    if (!processed || !current || current.revision !== receipt.revision ||
      current.profile_next_due !== receipt.profile_next_due) { return false; }
    current.profile_next_due = this.nextProfileRollup(profile);
    const batch = new IndexWriteBatch(this.paths.indexesRoot, this.storage);
    batch.writeJsonAtomic(this.storage.join(this.paths.indexesRoot, 'profile', 'state.json'), profile);
    batch.writeJsonAtomic(this.storage.join(this.paths.indexesRoot, 'completion.json'), current);
    batch.commit();
    return true;
  }

  private profileDomainKeys(): string[] {
    return DOMAIN_KEYS.filter((domain: string): boolean => domain !== 'other');
  }

  private emitProgress(progress: DataManagerProgressCallback | undefined, stage: string, message: string, current: number, total: number, percent: number): void {
    if (!progress) {
      return;
    }
    progress(createDataManagerProgress(stage, message, current, total, percent));
  }

  private profileDomainInputHash(domain: string, domainEvents: IndexedEvent[], modelConfig: DataManagerModelConfig): string {
    return this.storage.sha256Text('profile-evidence-v2:' + domain + ':' +
      this.modelClient.profileCacheIdentity(modelConfig) + ':' + profileEvidenceText(domainEvents));
  }

  private copyProfileDomain(domain: ProfileDomainState): ProfileDomainState {
    let range: StringMap = createStringMap();
    range.start_date = domain.date_range ? domain.date_range.start_date || '' : '';
    range.end_date = domain.date_range ? domain.date_range.end_date || '' : '';
    let copied: ProfileDomainState = {
      next_rollup_at: domain.next_rollup_at,
      domain: domain.domain,
      display_name: domain.display_name,
      input_hash: domain.input_hash,
      event_ids: (domain.event_ids || []).slice(),
      event_count: domain.event_count,
      date_range: range,
      short_summary: normalizeProfileShortSummary(domain.short_summary),
      summary: domain.summary,
      claims: (domain.claims || []).map((claim: ProfileClaim): ProfileClaim => {
        let item: ProfileClaim = {
          statement: claim.statement,
          kind: claim.kind,
          confidence: claim.confidence,
          event_ids: (claim.event_ids || []).slice(),
          evidence_count: claim.evidence_count,
          start_date: claim.start_date,
          end_date: claim.end_date,
          example: claim.example
        };
        return item;
      }),
      generation: domain.generation
    };
    return copied;
  }

  private normalizeProfileClaims(rawClaims: RawProfileClaim[], domainEvents: IndexedEvent[], domain: string): ProfileClaim[] {
    let eventMap: EventMap = {};
    domainEvents.forEach((event: IndexedEvent) => eventMap[event.event_id] = event);
    let result: ProfileClaim[] = [];
    let seen: BooleanMap = {};
    for (let raw of rawClaims) {
      let statement = normalizeFreeText(raw.statement || raw.claim || raw.summary);
      if (statement.length === 0 || seen[normalizeLookupText(statement)]) {
        continue;
      }
      let ids = stableUnique(raw.event_ids || []).filter((id: string) => eventMap[id] !== undefined);
      if (ids.length === 0) {
        continue;
      }
      let evidenceEvents = ids.map((id: string) => eventMap[id]).filter((event: IndexedEvent) => event !== undefined);
      let calendarOnly = evidenceEvents.every((event: IndexedEvent): boolean => event.calendar !== undefined);
      let kind = this.normalizeProfileKind(raw.kind);
      if (calendarOnly && kind !== 'topic' && kind !== 'observation') { continue; }
      let dateRange = this.eventDateRange(evidenceEvents);
      let claim: ProfileClaim = {
        statement: statement,
        kind: kind,
        confidence: calendarOnly && this.normalizeConfidence(raw.confidence) === 'high' ? 'medium' : this.normalizeConfidence(raw.confidence),
        event_ids: ids,
        evidence_count: ids.length,
        start_date: dateRange.start_date,
        end_date: dateRange.end_date,
        example: normalizeFreeText(raw.example) || (evidenceEvents.length > 0 ? evidenceEvents[evidenceEvents.length - 1].summary : '')
      };
      if (!this.isProfileClaimWorthy(claim, domain)) {
        continue;
      }
      result.push(claim);
      seen[normalizeLookupText(statement)] = true;
      if (result.length >= 8) {
        break;
      }
    }
    return result;
  }

  private normalizeProfileKind(value: string): string {
    let kind = normalizeFreeText(value);
    return ['preference', 'habit', 'topic', 'service', 'relation', 'place', 'observation'].indexOf(kind) >= 0 ? kind : 'observation';
  }

  private normalizeConfidence(value: string): string {
    let confidence = normalizeFreeText(value);
    return ['high', 'medium', 'low'].indexOf(confidence) >= 0 ? confidence : 'low';
  }

  private isProfileClaimWorthy(claim: ProfileClaim, domain: string): boolean {
    let statement = normalizeFreeText(claim.statement);
    if (statement.length === 0 || claim.evidence_count < 2) {
      return false;
    }
    if (this.looksLikeEventDetail(statement)) {
      return false;
    }
    if (domain !== 'other' && claim.kind === 'relation') {
      return false;
    }
    return true;
  }

  private looksLikeEventDetail(statement: string): boolean {
    if (/\d{4}年|\d{4}-\d{2}-\d{2}|\d{1,2}月\d{1,2}日|\d+(?:\.\d+)?元|¥\s*\d/.test(statement)) {
      return true;
    }
    let markers = ['订单状态', '实付', '下单时间', '当前页面', '记录显示', '分别为', '之前', '正在尝试', '这块'];
    for (let marker of markers) {
      if (statement.indexOf(marker) >= 0) {
        return true;
      }
    }
    return false;
  }

  private renderProfileMarkdown(profile: ProfileState): string {
    let range = profile.event_date_range || createStringMap();
    let startDate = normalizeFreeText(range.start_date) || '-';
    let endDate = normalizeFreeText(range.end_date) || '-';
    let lines: string[] = [
      '# 用户画像',
      '',
      `- 生成时间：${profile.generated_at || '-'}`,
      `- 覆盖事件：${profile.event_count} 条`,
      `- 时间范围：${startDate} ~ ${endDate}`,
      `- 画像条目：${profile.claim_count} 条`,
      ''
    ];
    this.profileDomainKeys().forEach((domain: string) => {
      let doc = profile.domains[domain];
      lines.push(`## ${displayDomainName(domain)}`, '');
      if (!doc) {
        lines.push(`当前记录还不足以形成稳定的${displayDomainName(domain)}领域画像。`, '');
        return;
      }
      let summary = normalizeFreeText(doc.summary);
      if (summary.length > 0) {
        lines.push(summary, '');
      }
      if (doc.claims.length === 0) {
        if (summary.length === 0) {
          lines.push(`当前记录还不足以形成稳定的${displayDomainName(domain)}领域画像。`, '');
        }
      } else {
        doc.claims.forEach((claim: ProfileClaim) => {
          lines.push(`- ${claim.statement}`);
        });
        lines.push('');
      }
    });
    return lines.join('\n');
  }

  private indexedTextMatchIds(keyword: string, events: EventMap, postings: StringArrayMap, textGetter: (event: IndexedEvent) => string): BooleanMap {
    let compactKeyword = normalizeLookupText(keyword);
    let result: BooleanMap = {};
    if (compactKeyword.length === 0) {
      Object.keys(events).forEach((id: string) => result[id] = true);
      return result;
    }
    let terms = indexTerms(compactKeyword);
    if (terms.length === 0) {
      Object.keys(events).forEach((id: string) => {
        if (normalizeLookupText(textGetter(events[id])).indexOf(compactKeyword) >= 0) {
          result[id] = true;
        }
      });
      return result;
    }
    let candidate: BooleanMap | null = null;
    terms.forEach((term: string) => {
      let ids: BooleanMap = {};
      (postings[term] || []).forEach((id: string) => ids[id] = true);
      if (candidate === null) {
        candidate = ids;
      } else {
        Object.keys(candidate).forEach((id: string) => {
          candidate![id] = candidate![id] && ids[id] === true;
        });
      }
    });
    if (candidate === null) {
      return result;
    }
    Object.keys(candidate).forEach((id: string) => {
      if ((candidate as BooleanMap)[id] && events[id] &&
        normalizeLookupText(textGetter(events[id])).indexOf(compactKeyword) >= 0) {
        result[id] = true;
      }
    });
    return result;
  }

  private entityMatchIds(selectors: string[]): BooleanMap {
    let document = this.storage.readJson<EntityDocument>(this.storage.join(this.paths.indexesRoot, 'entity', 'index.json'), this.emptyEntityDocument());
    let entities = document.entities || {};
    let aliasPostings = document.alias_postings || {};
    let result: BooleanMap = {};
    selectors.forEach((selector: string) => {
      let parts = selector.split(':');
      if (parts.length < 2) {
        return;
      }
      let lookup = entityLookupKey(parts[0], parts.slice(1).join(':'));
      (aliasPostings[lookup] || []).forEach((entityKey: string) => {
        let definition = entities[entityKey];
        if (!definition) {
          return;
        }
        definition.event_ids.forEach((id: string) => result[id] = true);
      });
    });
    return result;
  }

  private weekGroupKey(day: string): string {
    let time = dateToTime(day);
    if (time <= 0) {
      return day;
    }
    let date = new Date(time);
    let weekday = date.getDay();
    let delta = weekday === 0 ? -6 : 1 - weekday;
    return new Date(time + delta * 86400000).toISOString().substring(0, 10);
  }

  private weekStartDate(weekStart: string, month: string): string {
    return weekStart < month + '-01' ? month + '-01' : weekStart;
  }

  private weekEndDate(weekStart: string, month: string): string {
    let start = dateToTime(weekStart);
    if (start <= 0) {
      return weekStart;
    }
    let end = new Date(start + 6 * 86400000).toISOString().substring(0, 10);
    let monthLast = this.monthLastDate(month);
    return end <= monthLast ? end : monthLast;
  }

  private monthLastDate(month: string): string {
    return monthLastDateForTemporalIndex(month);
  }

  private eventDateRange(events: IndexedEvent[]): StringMap {
    let dates = events.map((event: IndexedEvent) => event.event_date).filter((date: string) => isIsoDate(date)).sort();
    let range: StringMap = createStringMap();
    range['start_date'] = '';
    range['end_date'] = '';
    if (dates.length > 0) {
      range.start_date = dates[0];
      range.end_date = dates[dates.length - 1];
    }
    return range;
  }

  private profileClaimCount(profile: ProfileState): number {
    let count = 0;
    this.profileDomainKeys().forEach((domain: string) => {
      let doc = profile.domains[domain];
      count += doc ? doc.claims.length : 0;
    });
    return count;
  }

  private emptyProfileState(): ProfileState {
    let domains: ProfileDomainMap = {};
    this.profileDomainKeys().forEach((domain: string) => {
      let range: StringMap = createStringMap();
      range['start_date'] = '';
      range['end_date'] = '';
      let domainState: ProfileDomainState = {
        domain: domain,
        display_name: DOMAIN_DISPLAY_NAMES[domain] || domain,
        input_hash: '',
        event_ids: [],
        event_count: 0,
        date_range: range,
        short_summary: '',
        summary: '',
        claims: [],
        generation: 'empty'
      };
      domains[domain] = domainState;
    });
    let eventRange: StringMap = createStringMap();
    eventRange['start_date'] = '';
    eventRange['end_date'] = '';
    return {
      generated_at: '',
      event_count: 0,
      event_date_range: eventRange,
      domains: domains,
      claim_count: 0
    };
  }

  private emptyManifest(): IndexManifest {
    let sources: SourceManifestMap = {};
    let enrichment: EnrichmentManifest = {
      schema: '',
      mode: '',
      base_url: ''
    };
    let manifest: IndexManifest = {
      generated_at: '',
      input_root: '',
      index_dir: '',
      run_root: '',
      enrichment: enrichment,
      entity_types: [],
      sources: sources
    };
    return manifest;
  }

  private emptyInvertedDocument(): InvertedDocument {
    let postings: StringArrayMap = {};
    let document: InvertedDocument = {
      postings: postings
    };
    return document;
  }

  private emptyHomeTodoDocument(): HomeTodoDocument {
    let deadlinePostings: StringArrayMap = {};
    let typePostings: StringArrayMap = {};
    let document: HomeTodoDocument = {
      deadline_postings: deadlinePostings,
      no_deadline_event_ids: [],
      type_postings: typePostings
    };
    return document;
  }

  private emptySourceDocument(): SourceDocument {
    let postings: StringArrayMap = {};
    let document: SourceDocument = {
      postings: postings
    };
    return document;
  }

  private emptyDomainDocument(): DomainDocument {
    let postings: StringArrayMap = {};
    DOMAIN_KEYS.forEach((domain: string) => postings[domain] = []);
    let document: DomainDocument = {
      postings: postings
    };
    return document;
  }

  private emptyWorkflowSceneDocument(): WorkflowSceneDocument {
    let postings: StringArrayMap = {};
    memorySceneConfigs().forEach((scene: WorkflowSceneConfig) => {
      let key = String(scene.sceneId);
      postings[key] = [];
    });
    let document: WorkflowSceneDocument = {
      postings: postings
    };
    return document;
  }

  private emptyEntityDocument(): EntityDocument {
    let entities: EntityDefinitionMap = {};
    let aliasPostings: StringArrayMap = {};
    let mentionAssignments: StringMap = createStringMap();
    let document: EntityDocument = {
      entities: entities,
      alias_postings: aliasPostings,
      mention_assignments: mentionAssignments
    };
    return document;
  }

  private hasEntityIndexData(document: EntityDocument): boolean {
    return document.entities !== undefined && document.alias_postings !== undefined;
  }

  private emptyTemporalDocument(): TemporalDocument {
    return {
      month: '',
      event_ids: [],
      weeks: []
    };
  }

  private emptyConsolidatedState(): ConsolidatedState {
    let dateRange: StringMap = createStringMap();
    let state: ConsolidatedState = {
      metadata: {
        source_date_range: dateRange,
        source_files: [],
        processed_entry_hashes: createStringMap(),
        latest_record_index: 0,
        dedup_window_size: 0,
        updated_at: '',
        total_records: 0,
        month: '',
        recent_match_days: 7,
        recent_match_max_records: 0
      },
      records: []
    };
    return state;
  }
}
