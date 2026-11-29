// The native logger keeps one compact record per request. Expand it only for display.
export function readableInferencePerfLog(logs: string): string {
  return logs.replace(/^\[LLM_PERF\] request=[^\r\n]+/gm, (line: string): string => {
    const fields = new Map<string, string>();
    for (const token of line.split(' ')) {
      const index = token.indexOf('=');
      if (index > 0) { fields.set(token.slice(0, index), token.slice(index + 1)); }
    }
    const numeric = ['prefill_tokens', 'decode_tokens', 'vision_ms', 'audio_ms', 'image_mp',
      'image_mp_s', 'prefill_ms', 'prefill_tps', 'total_prefill_ms', 'total_prefill_tps',
      'decode_ms', 'decode_tps', 'kv_tokens'];
    if (!numeric.every((key: string): boolean => fields.has(key) && Number.isFinite(Number(fields.get(key))))) {
      return line;
    }
    const seconds = (key: string): string => (Number(fields.get(key)) / 1000).toFixed(3) + ' s';
    const step = fields.get('step');
    return [
      '[LLM_PERF] ' + fields.get('request') + (step && step !== '-1' ? ' step ' + step : '') + ' perf',
      '  prefill tokens: ' + fields.get('prefill_tokens') + ' tokens',
      '  decode tokens: ' + fields.get('decode_tokens') + ' tokens',
      '  vision time: ' + seconds('vision_ms'),
      '  image pixels: ' + fields.get('image_mp') + ' MP',
      '  image throughput: ' + fields.get('image_mp_s') + ' MP/s',
      '  audio time: ' + seconds('audio_ms'),
      '  llm prefill time: ' + seconds('prefill_ms'),
      '  llm prefill speed: ' + fields.get('prefill_tps') + ' tokens/s',
      '  total prefill time: ' + seconds('total_prefill_ms'),
      '  total prefill speed: ' + fields.get('total_prefill_tps') + ' tokens/s',
      '  decode time: ' + seconds('decode_ms'),
      '  decode speed: ' + fields.get('decode_tps') + ' tokens/s',
      '  kv cache: ' + fields.get('kv_tokens') + ' tokens'
    ].join('\n');
  });
}
