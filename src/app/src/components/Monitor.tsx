import React, { lazy, Suspense, useCallback, useEffect, useMemo, useRef, useState } from 'react';
import { api, LoadedModel } from '../api';
import { capabilityFromLoaded } from '../modelCapabilities';
import { backendCompactLabel } from '../modelPresentation';
import { useServerRecipeNames } from '../hooks/useBackendCatalog';
import { useMonitorData } from '../hooks/useMonitorData';
import { monitorMemoryTopology } from '../features/monitor/memoryTopology';
import { percentDigits } from '../features/monitor/throughput';
import { evictionRuntimeSettingsFromConfig } from '../features/modelSettings/globalModelSettings';
import { WorkspaceActionButton, WorkspaceList, WorkspaceListRow, WorkspacePaneHeader } from './WorkspacePanels';
import { MonitorGpuVitals } from './MonitorGpuVitals';
import { useI18n } from '../i18n';

/* ── Helpers ───────────────────────────────────────────────── */

function pct(value: number | null): string {
  if (value == null || value < 0) return '—';
  return `${percentDigits(value)}%`;
}

function fmtNum(n: number): string {
  if (n >= 1_000_000) return `${(n / 1_000_000).toFixed(1)}M`;
  if (n >= 1_000) return `${(n / 1_000).toFixed(1)}K`;
  return n.toLocaleString();
}

function elapsed(startMs: number): string {
  const s = Math.floor((Date.now() - startMs) / 1000);
  const h = Math.floor(s / 3600);
  const m = Math.floor((s % 3600) / 60);
  const sec = s % 60;
  if (h > 0) return `${h}h ${m}m ${sec}s`;
  if (m > 0) return `${m}m ${sec}s`;
  return `${sec}s`;
}

function relativeTime(ms: number): string {
  const YEAR_2020_MS = 1577836800000;
  if (ms > YEAR_2020_MS) {
    const delta = Date.now() - ms;
    if (delta < 5000) return 'just now';
    if (delta < 60000) return `${Math.round(delta / 1000)}s ago`;
    if (delta < 3600000) return `${Math.round(delta / 60000)}m ago`;
    return `${Math.round(delta / 3600000)}h ago`;
  }
  const totalSec = Math.floor(ms / 1000);
  if (totalSec < 60) return `${totalSec}s uptime`;
  const m = Math.floor(totalSec / 60);
  if (m < 60) return `${m}m uptime`;
  const h = Math.floor(m / 60);
  return `${h}h ${m % 60}m uptime`;
}

function typeIcon(type: string): string {
  switch (type) {
    case 'llm': return 'LLM';
    case 'embedding': return 'Emb';
    case 'reranking': return 'Rank';
    case 'transcription': return 'ASR';
    case 'image': return 'Image';
    case 'audio-generation': return 'Audio';
    case 'tts': return 'TTS';
    case '3d':
    case 'model3d': return '3D';
    case 'video': return 'Video';
    default: return 'Model';
  }
}

function typeLabel(type: string, t: (key: string, values?: Record<string, string | number>) => string): string {
  switch (type) {
    case 'llm': return t('LLM');
    case 'embedding': return t('Embedding');
    case 'reranking': return t('Reranking');
    case 'transcription': return t('Transcription');
    case 'image': return t('Image');
    case 'audio-generation': return t('Audio generation');
    case 'tts': return t('TTS');
    case '3d':
    case 'model3d': return t('3D');
    case 'video': return t('Video');
    default: return t('Model');
  }
}

const SLOT_COLORS = [
  'var(--chart-series-1)',
  'var(--chart-series-2)',
  'var(--chart-series-3)',
  'var(--chart-series-4)',
  'var(--chart-series-5)',
  'var(--chart-series-6)',
];

/* ── SVG Ring Gauge with glow ──────────────────────────────── */

const RingGauge = React.memo<{
  value: number | null;
  max?: number;
  size?: number;
  label: string;
  unit?: string;
  color?: string;
  subtitle?: string;
  thresholdPercent?: number | null;
}>(({ value, max = 100, size = 110, label, unit = '%', color, subtitle, thresholdPercent = null }) => {
  const safeVal = value != null && value >= 0 ? value : 0;
  const pctVal = Math.min(100, (safeVal / max) * 100);
  const unavailable = value == null || value < 0;

  const r = 42;
  const circumference = 2 * Math.PI * r;
  const offset = circumference - (pctVal / 100) * circumference;
  const safeThreshold = thresholdPercent != null && Number.isFinite(thresholdPercent) && thresholdPercent > 0 && thresholdPercent <= 100
    ? thresholdPercent
    : null;
  const thresholdAngle = safeThreshold == null ? null : (safeThreshold / 100) * Math.PI * 2 - Math.PI / 2;
  const thresholdMarker = thresholdAngle == null ? null : {
    x1: 50 + Math.cos(thresholdAngle) * (r - 5),
    y1: 50 + Math.sin(thresholdAngle) * (r - 5),
    x2: 50 + Math.cos(thresholdAngle) * (r + 4),
    y2: 50 + Math.sin(thresholdAngle) * (r + 4),
  };

  const autoColor = pctVal < 50 ? 'var(--success)' : pctVal < 80 ? 'var(--accent)' : 'var(--danger)';
  const ringColor = color || autoColor;
  const filterId = `glow-${label.replace(/\s/g, '')}`;

  return (
    <div className="dash2-gauge">
      <svg width={size} height={size} viewBox="0 0 100 100" className="dash2-gauge__svg">
        <defs>
          <filter id={filterId} x="-50%" y="-50%" width="200%" height="200%">
            <feGaussianBlur stdDeviation="3" result="blur" />
            <feFlood floodColor={ringColor} floodOpacity="0.35" result="color" />
            <feComposite in="color" in2="blur" operator="in" result="glow" />
            <feMerge>
              <feMergeNode in="glow" />
              <feMergeNode in="SourceGraphic" />
            </feMerge>
          </filter>
        </defs>
        <circle cx="50" cy="50" r={r} fill="none"
          stroke="var(--border)" strokeWidth="5" />
        {!unavailable && pctVal > 0 && (
          <circle cx="50" cy="50" r={r} fill="none"
            stroke={ringColor} strokeWidth="5"
            strokeDasharray={circumference}
            strokeDashoffset={offset}
            strokeLinecap="round"
            transform="rotate(-90 50 50)"
            filter={`url(#${filterId})`}
            style={{ transition: 'stroke-dashoffset 0.8s cubic-bezier(0.4,0,0.2,1)' }}
          />
        )}
        {thresholdMarker && (
          <g className="dash2-gauge__threshold" data-eviction-threshold={safeThreshold}>
            <title>{`Eviction threshold: ${safeThreshold}%`}</title>
            <line {...thresholdMarker} />
          </g>
        )}
      </svg>
      <div className="dash2-gauge__center">
        <span className="dash2-gauge__value">
          {unavailable ? '—' : (unit === '%' ? percentDigits(safeVal) : safeVal.toFixed(1))}
        </span>
        <span className="dash2-gauge__unit">{unavailable ? '' : unit}</span>
      </div>
      <span className="dash2-gauge__label">{label}</span>
      {subtitle && <span className="dash2-gauge__sub">{subtitle}</span>}
    </div>
  );
});

/* ── Smooth chart wrapper ───────────────────────────────────── */

// Keep chart rendering in a nested async chunk so opening Monitor does not
// delay the monitor shell.
const LazyMonitorChart = lazy(() =>
  import(/* webpackChunkName: "monitor-charts" */ './MonitorChart')
);

const SmoothChart = React.memo<{
  data: Record<string, number>[];
  series: { key: string; color: string; name?: string }[];
  height?: number;
  unit?: string;
}>(({ data, series, height = 80, unit = '' }) => (
  <Suspense fallback={<div aria-hidden="true" style={{ height }} />}>
    <LazyMonitorChart data={data} series={series} height={height} unit={unit} />
  </Suspense>
));

/* ── Model row ─────────────────────────────────────────────── */

/**
 * The same loaded-model row the composer's picker renders. A monitoring view
 * showing what is resident, and a picker showing what you can switch to, are
 * looking at one list — so they use one row, eject included.
 */
const ModelRow = React.memo<{ model: LoadedModel; onEject: (name: string) => void; ejecting: boolean }>(
  ({ model, onEject, ejecting }) => {
    useServerRecipeNames();
    const facts = [
      model.recipe && backendCompactLabel(model.recipe),
      model.device,
      model.pid != null && `PID ${model.pid}`,
      relativeTime(model.last_use),
    ].filter(Boolean) as string[];

    return (
    <WorkspaceListRow
      selectable={false}
      capability={capabilityFromLoaded(model)}
      title={model.model_name}
      // Every row in this card is loaded, so the card heading carries that and
      // no row repeats it. Only an eject in flight is a state worth a dot.
      status={ejecting ? 'busy' : undefined}
      statusText={ejecting ? 'Ejecting…' : undefined}
      meta={facts}
      disabled={ejecting}
      ariaLabel={`${model.model_name}, ${facts.join(', ')}`}
      action={{
        icon: 'eject',
        label: `Eject model ${model.model_name}`,
        onClick: () => onEject(model.model_name),
        latched: true,
      }}
    />
    );
  },
);

/* ══════════════════════════════════════════════════════════════
   ██  MAIN MONITOR
   ══════════════════════════════════════════════════════════════ */

interface MonitorProps {
  isActive: boolean;
}

const Monitor: React.FC<MonitorProps> = ({ isActive }) => {
  const { t } = useI18n();
  const {
    health, stats, sysStats, systemInfo, slots, slotLive,
    lastError, slotsUnsupported, slotStatus, paused, setPaused,
    counters, getSlotTarget, loadedModels, refresh,
    latestTps, latestPP, activeSlotCount, overallCacheUtil,
    hasGpu, hasNpu, modelsByType,
    aggChartData, slotChartData, sysChartData, cacheChartData,
  } = useMonitorData(isActive);

  const [ejecting, setEjecting] = useState<string | null>(null);
  const [evictionThresholdPercent, setEvictionThresholdPercent] = useState<number | null>(null);
  const ejectingRef = useRef<string | null>(null);
  const handleEject = useCallback((modelName: string) => {
    if (ejectingRef.current) return;
    ejectingRef.current = modelName;
    setEjecting(modelName);
    void (async () => {
      try {
        await api.unloadModel(modelName);
        await refresh();
      } finally {
        ejectingRef.current = null;
        setEjecting(null);
      }
    })();
  }, [refresh]);

  useEffect(() => {
    if (!isActive) return;
    let cancelled = false;
    void api.getRuntimeConfig()
      .then(config => {
        if (cancelled) return;
        const eviction = evictionRuntimeSettingsFromConfig(config);
        setEvictionThresholdPercent(eviction.autoEvict ? eviction.autoEvictThresholdPercent : null);
      })
      .catch(() => {
        if (!cancelled) setEvictionThresholdPercent(null);
      });
    return () => { cancelled = true; };
  }, [isActive]);

  const memoryTopology = useMemo(() => monitorMemoryTopology(systemInfo), [systemInfo]);
  const ramUsedGb = sysStats?.memory_gb ?? null;
  const ramGaugeMax = memoryTopology.hostTotalGb
    ?? Math.max(64, Math.ceil((ramUsedGb || 0) / 16) * 16);
  const vramGaugeMax = memoryTopology.gpuTotalGb
    ?? Math.max(32, Math.ceil(((sysStats?.vram_gb ?? 0) || 0) / 8) * 8);
  const evictionThresholdText = evictionThresholdPercent == null
    ? null
    : `Eviction threshold: ${Number(evictionThresholdPercent.toFixed(2))}%`;
  const gpuDevices = sysStats?.gpus ?? [];
  const multiGpu = gpuDevices.length >= 2;
  const [selectedGpuId, setSelectedGpuId] = useState<string | null>(null);
  const selectedIndex = gpuDevices.findIndex(gpu => gpu.id === selectedGpuId);
  // A hidden or removed GPU must not become selected again when it reappears.
  useEffect(() => {
    if (selectedGpuId && sysStats?.gpus && (selectedIndex < 0 || selectedIndex >= 4)) {
      setSelectedGpuId(null);
    }
  }, [selectedGpuId, selectedIndex, sysStats?.gpus]);
  const activeGpuIndex = multiGpu && selectedIndex >= 0 && selectedIndex < 4 ? selectedIndex : 0;
  const activeGpu = multiGpu ? gpuDevices[activeGpuIndex] : null;

  /* ── Render ──────────────────────────────────────────────── */

  return (
    <section className="dash2 monitor-performance" data-view="monitor-performance">
      <div className="workspace-pane monitor-main">
        <WorkspacePaneHeader
          className="monitor-header"
          headingLevel={1}
          title={t('Performance')}
          subtitle={t('Throughput, capacity and resource utilization for this server session.')}
          actions={<div className="monitor-header__actions">
            <div className="monitor-header__server" data-connected={!!health}>
              <span className="dash2-bar__dot" data-connected={!!health} />
              <span><strong>{health ? `Lemonade ${health.version}` : t('Disconnected')}</strong>{health && <small>{elapsed(counters.sessionStart)}</small>}</span>
            </div>
            <WorkspaceActionButton
              size="small"
              appearance="secondary"
              icon={paused ? 'play' : 'pause'}
              className={`dash2-bar__btn${paused ? ' is-paused' : ''}`}
              onClick={() => setPaused(p => !p)}
              title={paused ? t('Resume monitor updates') : t('Pause monitor updates')}
              aria-label={paused ? t('Resume monitor updates') : t('Pause monitor updates')}
              data-monitor-poll-toggle>
              {paused ? t('Resume') : t('Pause')}
            </WorkspaceActionButton>
          </div>}
        />

      {lastError && <div className="dash2-err">{t('Warning')}: {lastError}</div>}

      <div className="dash2-scroll" role="region" aria-label={t('Performance')} tabIndex={0}>
        {/* ═══ HERO — Aggregate Throughput ═══ */}
        <div className="dash2-card">
          <h2 className="dash2-card__h">{t('Aggregate Throughput')}</h2>

          {/* Inline metrics — guaranteed visible with explicit colors */}
          <div className="dash2-hero-metrics">
            <div className="dash2-hero-metric">
              <span className="dash2-hero-metric__val dash2-hero-metric__val--tps">
                {latestTps > 0.05 ? latestTps.toFixed(1) : (counters.peakTps > 0 ? '0.0' : '—')}
              </span>
              <span className="dash2-hero-metric__unit">tok/s</span>
              {counters.peakTps > 0 && (
                <span className="dash2-hero-metric__peak">
                  {t('peak')} {counters.peakTps.toFixed(1)}
                </span>
              )}
            </div>
            <div className="dash2-hero-metric">
              <span className="dash2-hero-metric__val dash2-hero-metric__val--pp">
                {latestPP > 0.05 ? latestPP.toFixed(0) : (counters.peakPromptTps > 0 ? '0' : '—')}
              </span>
              <span className="dash2-hero-metric__unit">pp/s</span>
            </div>
            <div className="dash2-hero-metric">
              <span className="dash2-hero-metric__val dash2-hero-metric__val--stream">
                {activeSlotCount}
              </span>
              <span className="dash2-hero-metric__unit">
                {t(activeSlotCount === 1 ? 'stream' : 'streams')}
              </span>
            </div>
            <div className="dash2-hero-metric__totals">
              <span>{t('{count} total tokens', { count: fmtNum(counters.totalTokensGenerated) })}</span>
            </div>
          </div>

          <SmoothChart
            data={aggChartData}
            series={[
              { key: 'genTps', color: 'var(--chart-series-1)', name: t('Generation TPS') },
              { key: 'ppTps', color: 'var(--chart-series-2)', name: t('Prompt Processing') },
            ]}
            height={120}
            unit=" tok/s"
          />
          <div className="dash2-chart-legend">
            <span className="dash2-chart-legend__item">
              <span className="dash2-chart-legend__swatch dash2-chart-legend__swatch--tps" />
              {t('Generation TPS')}
            </span>
            <span className="dash2-chart-legend__item">
              <span className="dash2-chart-legend__swatch dash2-chart-legend__swatch--pp" />
              {t('Prompt Processing')}
            </span>
          </div>
        </div>

        {/* ═══ Parallel Slots — Per-Slot Metrics ═══ */}
        {slots.length > 0 ? (
          <div className="dash2-card">
            <h2 className="dash2-card__h">
              {t('Parallel Slots')}
              <span className="dash2-card__badge">{t('{active} / {total} active', { active: activeSlotCount, total: slots.length })}</span>
            </h2>
            <SmoothChart
              data={slotChartData}
              series={slots.map((s, i) => ({
                key: `slot${s.id}`,
                color: SLOT_COLORS[i % SLOT_COLORS.length],
                name: t('Slot {id}', { id: s.id }),
              }))}
              height={160}
              unit=" tok/s"
            />
            <div className="dash2-slot-legend">
              {slots.map((s, i) => {
                const live = slotLive[s.id];
                const target = getSlotTarget(s.id);
                // Use the higher of poll-based live TPS or smoothed WS target
                const tps = Math.max(live?.tps || 0, target?.tps || 0);
                const isActive = tps > 0.05 || live?.isActive || target?.isActive || s.is_processing;
                const color = SLOT_COLORS[i % SLOT_COLORS.length];
                // Use target cacheUtil (updated from poll) — more reliable than
                // recalculating from cache_tokens which may be empty between requests
                const cu = target?.cacheUtil || 0;
                return (
                  <div key={s.id} className={`dash2-slot-legend__item${isActive ? '' : ' dash2-slot-legend__item--idle'}`}>
                    <span className="dash2-slot-legend__dot" style={{ background: color, boxShadow: isActive ? `0 0 6px ${color}` : 'none' }} />
                    <span className="dash2-slot-legend__label">{t('Slot {id}', { id: s.id })}</span>
                    <span className={`dash2-slot-legend__tps ${isActive ? 'dash2-slot-legend__tps--active' : 'dash2-slot-legend__tps--idle'}`}>
                      {tps > 0.05 ? `${tps.toFixed(1)} tok/s` : t('idle')}
                    </span>
                    <span className="dash2-slot-legend__kv">
                      KV {pct(cu)}
                    </span>
                  </div>
                );
              })}
            </div>
          </div>
        ) : (
          <div className="dash2-card dash2-card--notice">
            <h2 className="dash2-card__h">{t('Parallel Slots')}</h2>
            <p className="dash2-card__text">
              {slotsUnsupported ? t('No compatible slot data for the loaded backend.') : t('No slot data yet.')} {t(slotStatus)}
            </p>
          </div>
        )}

        {/* ═══ Two-column: System Vitals | Last Inference ═══ */}
        <div className="dash2-grid-2col">
          <div className={multiGpu ? 'dash2-card dash2-card--vitals-multi' : 'dash2-card'}>
            <h2 className="dash2-card__h">{t('System Vitals')}</h2>
            <div className="dash2-gauges">
              <RingGauge label="CPU" value={sysStats?.cpu_percent ?? null}
                subtitle={pct(sysStats?.cpu_percent ?? null)} />
              {memoryTopology.unified ? (
                <RingGauge
                  label={t('RAM / VRAM')}
                  value={ramUsedGb}
                  max={ramGaugeMax}
                  unit="GB"
                  color="var(--info)"
                  thresholdPercent={memoryTopology.hostTotalGb != null ? evictionThresholdPercent : null}
                  subtitle={[
                    ramUsedGb == null ? t('Shared memory pool') : t('{value} GB used · shared pool', { value: ramUsedGb.toFixed(1) }),
                    memoryTopology.hostTotalGb == null ? evictionThresholdText : null,
                  ].filter(Boolean).join(' · ')}
                />
              ) : (
                <RingGauge label="RAM" value={ramUsedGb} max={ramGaugeMax} unit="GB"
                  color="var(--info)" subtitle={ramUsedGb == null ? '—' : `${ramUsedGb.toFixed(1)} GB`} />
              )}
              {!multiGpu && hasGpu && <RingGauge label="GPU" value={sysStats!.gpu_percent!}
                color="var(--accent)" subtitle={pct(sysStats!.gpu_percent)} />}
              {!multiGpu && !memoryTopology.unified && hasGpu && sysStats!.vram_gb != null && sysStats!.vram_gb >= 0 && (
                <RingGauge label="VRAM" value={sysStats!.vram_gb!} max={vramGaugeMax} unit="GB"
                  color="var(--warn)" thresholdPercent={memoryTopology.gpuTotalGb != null ? evictionThresholdPercent : null}
                  subtitle={[
                    `${sysStats!.vram_gb!.toFixed(1)} GB`,
                    memoryTopology.gpuTotalGb == null ? evictionThresholdText : null,
                  ].filter(Boolean).join(' · ')} />
              )}
              {hasNpu && <RingGauge label="NPU" value={sysStats!.npu_percent!}
                color="var(--chart-series-4)" subtitle={pct(sysStats!.npu_percent)} />}
              <RingGauge label={t('KV Cache')} value={overallCacheUtil}
                color="var(--warn)" subtitle={pct(overallCacheUtil)} />
            </div>
            {multiGpu && <MonitorGpuVitals gpus={gpuDevices} selectedId={activeGpu?.id ?? null} onSelect={setSelectedGpuId} thresholdPercent={evictionThresholdPercent} t={t} />}
            <SmoothChart
              data={sysChartData}
              series={[
                { key: 'cpu', color: 'var(--chart-series-3)', name: 'CPU %' },
                ...(multiGpu && activeGpu
                  ? [{ key: `gpu:${activeGpu.id}`, color: 'var(--chart-series-1)', name: `GPU ${activeGpuIndex} %` }]
                  : hasGpu ? [{ key: 'gpu', color: 'var(--chart-series-1)', name: 'GPU %' }] : []),
              ]}
              height={56}
              unit="%"
            />
          </div>

          {stats ? (
            <div className="dash2-card">
              <h2 className="dash2-card__h">{t('Last Inference')}</h2>
              <div className="dash2-inf-grid">
                <div className="dash2-inf">
                  <span className="dash2-inf__v">{stats.tokens_per_second > 0 ? stats.tokens_per_second.toFixed(1) : '—'}</span>
                  <span className="dash2-inf__l">{t('Decode tok/s')}</span>
                </div>
                <div className="dash2-inf">
                  <span className="dash2-inf__v">{stats.time_to_first_token > 0 ? `${(stats.time_to_first_token * 1000).toFixed(0)}` : '—'}</span>
                  <span className="dash2-inf__l">{t('TTFT (ms)')}</span>
                </div>
                <div className="dash2-inf">
                  <span className="dash2-inf__v">{stats.prompt_tokens || stats.input_tokens}</span>
                  <span className="dash2-inf__l">{t('Prompt Tokens')}</span>
                </div>
                <div className="dash2-inf">
                  <span className="dash2-inf__v">{stats.output_tokens}</span>
                  <span className="dash2-inf__l">{t('Completion Tokens')}</span>
                </div>
              </div>
              <div className="dash2-mt-auto">
                <SmoothChart
                  data={cacheChartData}
                  series={[{ key: 'cache', color: 'var(--chart-cache)', name: 'KV Cache %' }]}
                  height={56}
                  unit="%"
                />
              </div>
            </div>
          ) : (
            <div className="dash2-card">
              <h2 className="dash2-card__h">{t('Last Inference')}</h2>
              <div className="dash2-empty">{t('No inference data yet. Send a request to see stats.')}</div>
            </div>
          )}
        </div>

        {/* ═══ Two-column: Loaded Models | Model Capacity ═══ */}
        <div className="dash2-grid-2col">
          <div className="dash2-card">
            <h2 className="dash2-card__h">
              {t('Loaded Models')}
              {loadedModels.length > 0 && <span className="dash2-card__badge">{loadedModels.length}</span>}
            </h2>
            {loadedModels.length === 0 ? (
              <div className="dash2-empty">{t('No models loaded')}</div>
            ) : (
              <WorkspaceList className="dash2-models" label={t('Loaded models')} selectable={false}>
                {loadedModels.map(m => (
                  <ModelRow
                    key={m.model_name}
                    model={m}
                    onEject={handleEject}
                    ejecting={ejecting === m.model_name}
                  />
                ))}
              </WorkspaceList>
            )}
          </div>

          {health?.max_models ? (
            <div className="dash2-card">
              <h2 className="dash2-card__h">{t('Model Capacity')}</h2>
              <div className="dash2-caps">
                {Object.entries(health.max_models).map(([type, max]) => {
                  const loaded = modelsByType[type]?.length || 0;
                  const pctUsed = max > 0 ? (loaded / max) * 100 : 0;
                  return (
                    <div className="dash2-cap" key={type}>
                      <span className="dash2-cap__type">{typeIcon(type)} {typeLabel(type, t)}</span>
                      <div className="dash2-cap__track">
                        <div className="dash2-cap__fill" style={{
                          width: `${Math.min(100, pctUsed)}%`,
                          background: pctUsed >= 100 ? 'var(--danger)' : 'var(--accent)',
                        }} />
                      </div>
                      <span className="dash2-cap__label">{loaded} / {max}</span>
                    </div>
                  );
                })}
              </div>
            </div>
          ) : (
            <div className="dash2-card">
              <h2 className="dash2-card__h">{t('Model Capacity')}</h2>
              <div className="dash2-empty">{t('Connect to a server to see capacity')}</div>
            </div>
          )}
        </div>

        {/* ═══ Session Summary (hidden until inference happens) ═══ */}
        {(counters.totalTokensGenerated > 0 || counters.totalPromptTokens > 0 || counters.peakTps > 0) && (
        <div className="dash2-card dash2-card--summary">
          <h3 className="dash2-card__h">{t('Session Summary')}</h3>
          <div className="dash2-summary">
            <span className="dash2-summary__item">
              <span className="dash2-summary__val">{fmtNum(counters.totalTokensGenerated)}</span>
              <span className="dash2-summary__lbl">{t('Tokens generated')}</span>
            </span>
            <span className="dash2-summary__item">
              <span className="dash2-summary__val">{fmtNum(counters.totalPromptTokens)}</span>
              <span className="dash2-summary__lbl">{t('Tokens processed')}</span>
            </span>
            <span className="dash2-summary__item">
              <span className="dash2-summary__val">{counters.peakTps > 0 ? counters.peakTps.toFixed(1) : '—'}</span>
              <span className="dash2-summary__lbl">{t('Peak TPS')}</span>
            </span>
            <span className="dash2-summary__item">
              <span className="dash2-summary__val">{elapsed(counters.sessionStart)}</span>
              <span className="dash2-summary__lbl">{t('Session time')}</span>
            </span>
          </div>
        </div>
        )}
      </div>
      </div>
    </section>
  );
};

export default Monitor;
