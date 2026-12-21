// Optional guided tap calibration. To drop it, delete this file; the page works without it.
window.autoTune = (() => {
  const STEPS = [
    { text: 'Single tap the TOP', taps: 1, kind: 'top' },
    { text: 'Double tap the TOP', taps: 2, kind: 'top' },
    { text: 'Double tap the FRONT', taps: 2, kind: 'side' },
    { text: 'Double tap the RIGHT side', taps: 2, kind: 'side' },
    { text: 'Double tap the BACK', taps: 2, kind: 'side' },
    { text: 'Double tap the LEFT side', taps: 2, kind: 'side' },
  ];
  const WIDE = { minPeakMg: 80, startMg: 80, doubleMinMs: 80, doubleMaxMs: 700 };
  let el, ctx, step, got, seq, timer, saved, result;
  let repeats = 5;

  const render = (...kids) => el.replaceChildren(ctx.h('h2', {}, 'Auto-tune'), ...kids);

  function intro() {
    render(
      ctx.h('p', { class: 'dim' }, 'Guides you through a set of taps and suggests values. Nothing changes until you apply them.'),
      ctx.h('div', { class: 'field' },
        ctx.h('label', {}, ctx.h('span', {}, 'Repeats per gesture'), ctx.h('strong', { id: 'atRepeats' }, String(repeats))),
        ctx.h('input', { type: 'range', min: 1, max: 10, step: 1, value: repeats, 'aria-label': 'Repeats per gesture', oninput: (e) => {
          repeats = +e.target.value;
          document.getElementById('atRepeats').textContent = repeats;
        } })),
      ctx.h('button', { onclick: start }, 'Start'));
  }

  async function start() {
    saved = { ...ctx.settings().tap };
    await ctx.api('/api/settings', { tap: { ...saved, ...WIDE } });
    await ctx.api('/api/tap/test', { on: true });
    seq = (await ctx.api('/api/tap/log?since=999999')).seq;
    step = 0;
    got = STEPS.map(() => []);
    show();
    timer = setTimeout(poll, 400);
  }

  function show() {
    const s = STEPS[step];
    render(ctx.h('p', { style: 'font-size:20px;font-weight:600' }, s.text), ctx.h('p', { class: 'dim' }, `${got[step].length} of ${repeats} · wait about 2 seconds between gestures`), ctx.h('button', { class: 'ghost', onclick: cancel }, 'Cancel'));
  }

  async function poll() {
    try {
      const d = await ctx.api('/api/tap/log?since=' + seq);
      seq = d.seq;
      for (const e of d.events) {
        const s = STEPS[step];
        if (e.taps === s.taps) got[step].push(e);
        if (got[step].length >= repeats && ++step >= STEPS.length) return finish();
      }
      show();
    } catch (e) {}
    timer = setTimeout(poll, 400);
  }

  async function restore() {
    clearTimeout(timer);
    await ctx.api('/api/settings', { tap: saved });
    await ctx.api('/api/tap/test', { on: false });
  }

  async function cancel() {
    await restore();
    intro();
  }

  function compute() {
    const all = got.flat();
    const zOf = (kind) => got.filter((_, i) => STEPS[i].kind === kind).flat().map((e) => +e.z);
    const zTop = Math.min(...zOf('top'));
    const zSide = Math.max(...zOf('side'));
    const weakest = Math.min(...all.map((e) => Math.max(...e.peak.map(Math.abs))));
    const gaps = all.filter((e) => e.gap > 0).map((e) => e.gap);
    return {
      separated: zTop > zSide,
      zTop,
      zSide,
      tap: {
        ...saved,
        topZShare: +((zTop + zSide) / 2).toFixed(2),
        minPeakMg: Math.max(80, Math.round(weakest * 0.7 / 10) * 10),
        doubleMinMs: Math.max(80, Math.round(Math.min(...gaps) * 0.6 / 10) * 10),
        doubleMaxMs: Math.min(900, Math.round(Math.max(...gaps) * 1.5 / 10) * 10),
      },
    };
  }

  async function finish() {
    await restore();
    result = compute();
    const t = result.tap;
    render(
      ctx.h('p', { class: result.separated ? 'dim' : 'err' }, result.separated ? `Top taps measured at least ${result.zTop.toFixed(2)}, side taps at most ${result.zSide.toFixed(2)}.` : 'Top and side taps overlapped, so these values may misread some taps. Try again with firmer taps.'),
      ctx.h('p', {}, `Suggested: strength ${t.minPeakMg} mg, separation ${t.topZShare}, double tap ${t.doubleMinMs}–${t.doubleMaxMs} ms`),
      ctx.h('div', { class: 'row' }, ctx.h('button', { onclick: apply }, 'Apply'), ctx.h('button', { class: 'ghost', onclick: intro }, 'Discard'))
    );
  }

  async function apply() {
    await ctx.api('/api/settings', { tap: result.tap });
    await ctx.reload();
  }

  return { mount(target, context) { el = target; ctx = context; intro(); } };
})();
