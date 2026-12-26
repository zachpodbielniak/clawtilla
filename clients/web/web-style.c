/*
 * web-style.c - The stylesheet
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of clawtilla.
 *
 * Kept apart from the markup for the same reason the GTK client keeps its
 * CSS out of clawt-window.c: a stylesheet read as one piece is a design,
 * and the same rules scattered through the code that emits elements are
 * a pile of decisions nobody can see the shape of.
 *
 * Every colour is a token defined on bare :root, redefined under
 * prefers-color-scheme for the default "follow the system" case and again
 * under [data-theme] so an explicit choice wins in both directions.  A
 * colour whose only definition is inside a media query has no value at
 * all for a reader whose browser does not match it.
 */

#include "web-ui.h"

const gchar *clawt_web_stylesheet(void);

const gchar *
clawt_web_stylesheet(void)
{
    return
    ":root{"
      "--canvas:#FBFBFA;--surface:#FFFFFF;--surface-2:#F7F6F3;"
      "--line:#EAEAEA;--line-strong:#DCDCDA;"
      /*
       * --muted was #787774, which is 4.32:1 on the canvas and
       * 4.14:1 on surface-2 -- under AA's 4.5 for small text, and
       * this is the token every secondary annotation in the client
       * uses: timestamps, day dividers, a link's target beside it,
       * every `.muted` span.  It is the only value in any of the
       * four palettes that was under, and darkening it by 8% clears
       * every light background with room (4.99 / 5.17 / 4.78) while
       * staying the lightest text token, so the hierarchy below --ink
       * and --ink-2 is unchanged.  tests/test-web-render.c checks
       * all four palettes now, so the next one added cannot ship
       * under it quietly.
       */
      "--ink:#111111;--ink-2:#2F3437;--muted:#6E6D6B;"
      "--good-bg:#EDF3EC;--good-fg:#346538;"
      "--warn-bg:#FBF3DB;--warn-fg:#956400;"
      "--bad-bg:#FDEBEC;--bad-fg:#9F2F2D;"
      "--info-bg:#E1F3FE;--info-fg:#1F6C9F;"
      "--neutral-bg:#F1F1EF;--neutral-fg:#5F5E5B;"
      /* colour emoji faces last, so an emoji is drawn in colour (0.83.0) */
      "--sans:system-ui,-apple-system,'Segoe UI','Helvetica Neue',Arial,sans-serif,"
      "'Noto Color Emoji','Apple Color Emoji','Segoe UI Emoji',emoji;"
      "--serif:ui-serif,'Iowan Old Style','Palatino Linotype',Palatino,Georgia,serif;"
      "--mono:ui-monospace,'SF Mono','JetBrains Mono','DejaVu Sans Mono',monospace;"
      "--radius:8px;--radius-sm:5px;"
      /*
       * The avatar column a body is indented past -- 28px of face and
       * its 8px gap.  A token rather than a literal because the
       * composer has to agree with a number it does not draw: the
       * transcript spends this on the avatar and the composer spent
       * nothing, so the entry sat in the one column deliberately kept
       * empty, which is the strongest vertical line on the page in the
       * wrong place.  Four rules read it now and none of them can
       * drift.  clawt_chat_body_inset() states the same derivation for
       * the GTK client, whose own pair of numbers is different.
       */
      "--chat-gutter:36px;"
      /*
       * The column and the gap between runs, as tokens rather than
       * literals, so the shipped design and a reader's override use one
       * mechanism.  clawt_appearance_to_css() redefines these on :root
       * when somebody has set them, and emits nothing when they have
       * not -- which is why the value lives here rather than being
       * written into the appearance sheet as a default.
       *
       * Nine tenths of what the chat body has to give, which is
       * CLAWT_APPEARANCE_DEFAULT_PERCENT and the same column the GTK
       * client ships.  It was 40rem -- measured rather than chosen, at
       * 89 characters a line -- and that is a good column and a bad
       * default: it leaves most of a wide display empty, and the reader
       * who wants the conversation to use the screen had to convert
       * their monitor's width to rem to say so.
       *
       * A percentage resolves against each element's own containing
       * block, so this only holds the transcript and the composer on
       * one column because `.transcript` and `.composer` carry
       * identical horizontal padding -- including in the narrow
       * override below, which sets both in one declaration for exactly
       * this reason.
       */
      /*
       * The run gap, and the message gap derived from it.
       *
       * Measured in the browser at the default font: a line is 22px and
       * a markdown paragraph break is one blank line, so 22px of clear
       * space.  The shipped run gap was 26 -- four pixels more than a
       * paragraph, which is not a break a reader can see -- and a new
       * message got 6, a quarter of a paragraph.  Both are now a third
       * of a line apart: 22 / 29 / 36.
       *
       * The message gap is calc()'d off the run gap rather than being a
       * second setting, so a reader who widens the run gap keeps the
       * ordering instead of re-inverting it with one knob.
       */
      "--chat-measure:90%;"
      "--chat-run-gap:36px;--chat-msg-gap:calc(var(--chat-run-gap) - 7px);"
      /* Overridable per browser from the appearance page; the rest of the
       * sheet reads these rather than naming a size directly. */
      "--font-size:14px;--mono-size:12.5px;"
    "}"
    "@media (prefers-color-scheme:dark){:root:not([data-theme=\"light\"]){"
      "--canvas:#151514;--surface:#1C1C1B;--surface-2:#232322;"
      "--line:#2E2E2C;--line-strong:#3A3A38;"
      "--ink:#EDEDEB;--ink-2:#D6D6D3;--muted:#918F8A;"
      "--good-bg:#1D2A1E;--good-fg:#8FCB94;"
      "--warn-bg:#2E2718;--warn-fg:#D9AF56;"
      "--bad-bg:#2E1C1D;--bad-fg:#E08C8A;"
      "--info-bg:#16252E;--info-fg:#7CBDE0;"
      "--neutral-bg:#252524;--neutral-fg:#9C9A95;"
    "}}"
    ":root[data-theme=\"dark\"]{"
      "--canvas:#151514;--surface:#1C1C1B;--surface-2:#232322;"
      "--line:#2E2E2C;--line-strong:#3A3A38;"
      "--ink:#EDEDEB;--ink-2:#D6D6D3;--muted:#918F8A;"
      "--good-bg:#1D2A1E;--good-fg:#8FCB94;"
      "--warn-bg:#2E2718;--warn-fg:#D9AF56;"
      "--bad-bg:#2E1C1D;--bad-fg:#E08C8A;"
      "--info-bg:#16252E;--info-fg:#7CBDE0;"
      "--neutral-bg:#252524;--neutral-fg:#9C9A95;"
    "}"

    /*
     * Catppuccin Mocha, the same palette clawt-appearance.c gives the
     * GTK client -- the colours are shared, the mechanism cannot be.
     * There it redefines libadwaita's named colours; here the sheet is
     * ours, so the palette lands on our own tokens instead.
     *
     * Mocha: base #1e1e2e, mantle #181825, crust #11111b, surface0
     * #313244, surface1 #45475a, text #cdd6f4, subtext0 #a6adc8,
     * blue #89b4fa, green #a6e3a1, yellow #f9e2af, red #f38ba8.
     *
     * After the two dark blocks above, deliberately. A palette carries
     * data-theme too, so `:root:not([data-theme="light"])` matches it as
     * well; the specificity is identical and source order is what
     * settles it. Moving this above them silently gives a Mocha reader
     * the plain dark greys under prefers-color-scheme: dark.
     */
    ":root[data-theme=\"catppuccin-mocha\"]{"
      "--canvas:#1e1e2e;--surface:#181825;--surface-2:#313244;"
      "--line:#313244;--line-strong:#45475a;"
      "--ink:#cdd6f4;--ink-2:#bac2de;--muted:#a6adc8;"
      "--good-bg:#1f2a24;--good-fg:#a6e3a1;"
      "--warn-bg:#2b2620;--warn-fg:#f9e2af;"
      "--bad-bg:#2c2028;--bad-fg:#f38ba8;"
      "--info-bg:#1d2436;--info-fg:#89b4fa;"
      "--neutral-bg:#313244;--neutral-fg:#a6adc8;"
    "}"

    "*{box-sizing:border-box}"
    /* Native theme tokens and restrained spacing keep navigation readable
     * in every palette, including user overrides and keyboard-only use. */
    ":focus-visible{outline:2px solid var(--info-fg);outline-offset:3px}"
    ".navigation-launch{margin:12px 12px 4px;padding:10px 12px;"
      "border:1px solid var(--line-strong);border-radius:8px;"
      "color:var(--ink-2);text-decoration:none;font-weight:500}"
    ".navigation-launch:hover{background:var(--surface-2)}"
    ".navigation-page{max-width:42rem;margin:auto;padding:24px 20px 48px}"
    ".navigation-page h2.section{font-size:28px;margin:24px 0 8px;letter-spacing:-.02em}"
    ".navigation-search{display:flex;gap:8px;margin:24px 0 16px}"
    ".navigation-search input{flex:1;min-width:0}"
    ".navigation-results{border:1px solid var(--line);border-radius:12px;overflow:hidden}"
    ".navigation-result{display:block;padding:14px 18px;text-decoration:none;color:var(--ink)}"
    ".navigation-result+.navigation-result{border-top:1px solid var(--line)}"
    ".navigation-result:hover,.navigation-result:focus-visible{background:var(--surface-2)}"
    ".navigation-result:focus-visible{outline-offset:-3px}"
    ".navigation-result p{margin:0;overflow-wrap:anywhere}"
    ".navigation-result .navigation-name{font-weight:600;margin-bottom:4px}"
    ".navigation-count{font-variant-numeric:tabular-nums;font-size:13px}"
    "@media(prefers-reduced-motion:reduce){*,*::before,*::after{"
      "scroll-behavior:auto!important;transition:none!important;animation:none!important}}"
    "html,body{height:100%}"
    "body{margin:0;background:var(--canvas);color:var(--ink);"
      "font-family:var(--sans);font-size:var(--font-size);line-height:1.6;"
      "-webkit-font-smoothing:antialiased}"

    /* ── Frame ── */
    /*
     * 100vh is the viewport with the URL bar retracted, so on a phone
     * the app box is taller than what is visible and the composer --
     * the bottom row of this grid -- starts below the fold.  100dvh
     * is the height that is actually there.
     *
     * Declared twice rather than once: a browser that does not know
     * dvh drops the second and keeps the first, and there is no
     * @supports needed for that.
     */
    /*
     * The middle track is the drag handle.  17rem is the width when
     * nothing has been dragged: --clawt-sidebar is set from the browser's
     * own storage, and a missing variable keeps this default.  minmax
     * on the page so a long transcript scrolls inside the column instead
     * of widening it.
     */
    ".app{display:grid;grid-template-columns:var(--clawt-sidebar,17rem) 6px minmax(0,1fr);"
      "height:100vh;height:100dvh}"
    ".sidebar{grid-column:1;border-right:1px solid var(--line);background:var(--surface);"
      "display:flex;flex-direction:column;min-height:0;min-width:0}"
    ".sidebar-resize{grid-column:2;cursor:col-resize;touch-action:none;"
      "padding:0;border:0;background:transparent}"
    ".sidebar-resize:hover,.sidebar-resize:focus{background:color-mix(in srgb,"
      "currentColor 22%, transparent);outline:none}"
    /*
     * Wraps: the wordmark and three tabs (Memory, Settings, Alerts) are
     * wider than the 17rem column, and unwrapped the last one -- Alerts,
     * the only way to the Notifications page -- was pushed out under the
     * main pane, its count peeking from the pane's edge.  The wordmark
     * takes its own line, so the tabs share one row beneath it at the
     * start, as they read; min-width:0 on the sidebar keeps a long label
     * in its column too.
     */
    ".sidebar-head{padding:20px 20px 14px;border-bottom:1px solid var(--line);"
      "display:flex;flex-wrap:wrap;align-items:baseline;gap:6px 2px}"
    /* the wordmark on its own line, the tabs in one row under it */
    ".sidebar-head .wordmark{flex-basis:100%;margin-bottom:4px}"
    ".wordmark{font-family:var(--serif);font-size:19px;letter-spacing:-0.02em;"
      "line-height:1.1;margin:0}"
    ".sidebar-scroll{overflow-y:auto;flex:1;min-height:0;padding:8px 0 16px}"
    ".sidebar-foot{border-top:1px solid var(--line);padding:12px;"
      "display:flex;gap:8px;flex-wrap:wrap}"
    ".content{grid-column:3;display:flex;flex-direction:column;min-width:0;min-height:0}"
    ".topbar{border-bottom:1px solid var(--line);background:var(--surface);"
      "padding:0 24px;display:flex;align-items:center;gap:20px;"
      "min-height:56px;flex-wrap:wrap}"
    ".view{flex:1;overflow-y:auto;min-height:0}"
    ".view-pad{padding:32px 32px 48px;max-width:60rem}"
    ".view-wide{padding:32px 32px 48px}"

    /* ── Nav ── */
    ".tabs{display:flex;gap:2px;flex-wrap:wrap}"
    ".tab{padding:6px 12px;border-radius:var(--radius-sm);color:var(--muted);"
      "text-decoration:none;font-size:13px;transition:background 160ms,color 160ms}"
    ".tab:hover{background:var(--surface-2);color:var(--ink)}"
    ".tab[aria-current=\"page\"]{background:var(--surface-2);color:var(--ink);"
      "font-weight:600}"
    ".topbar-title{font-family:var(--serif);font-size:17px;margin:0;"
      "letter-spacing:-0.02em;white-space:nowrap}"
    ".topbar-spacer{flex:1}"

    /* ── Agent rows ── */
    ".team-head{display:flex;align-items:center;gap:8px;width:100%;"
      "padding:12px 20px 6px;background:none;border:0;cursor:pointer;"
      "font:inherit;color:var(--muted);text-align:left}"
    ".team-head:hover{color:var(--ink)}"
    ".team-name{font-size:12px;letter-spacing:0.02em;"
      "font-weight:600}"
    ".team-tally{font-family:var(--mono);font-size:11px;color:var(--muted)}"
    /*
     * A heading is one line however long its tags are: a badge in it
     * shrinks and ellipsizes, and the team's name keeps what it needs.
     * Without this, "ephemeral, acme:night-shift" made the whole sidebar
     * scroll sideways.  min-width:0 because a flex item will not shrink
     * below its content otherwise.
     */
    ".team-head{box-sizing:border-box;min-width:0}"
    ".team-name{flex:none}"
    ".team-head>.badge{min-width:0;flex:0 1 auto;overflow:hidden;"
      "text-overflow:ellipsis;white-space:nowrap}"
    ".team-caret{font-family:var(--mono);font-size:11px;width:1em}"
    /*
     * Linked fleets (0.67.0).  The chips are buttons in one form, styled
     * as the small pills the GTK client draws, several to a line; the
     * fold caret is a button too and must not look like one.
     */
    ".fed-fleets{margin:14px 0 6px}"
    ".fed-title{padding:0 20px 6px;font-size:11px;font-weight:600;"
      "letter-spacing:.06em;text-transform:uppercase;color:var(--muted)}"
    ".fed-chips{display:flex;flex-wrap:wrap;gap:4px;padding:0 14px 6px}"
    ".fed-chip{font:inherit;font-size:11px;padding:1px 9px;"
      "border-radius:9999px;border:1px solid var(--line);"
      "background:transparent;color:var(--ink-2);cursor:pointer}"
    ".fed-chip:hover{background:var(--surface-2)}"
    ".fed-chip.on{background:var(--info-bg);color:var(--info-fg);"
      "border-color:transparent}"
    "button.team-caret{border:0;background:none;padding:0;cursor:pointer;"
      "color:inherit}"
    ".fed-section.fed-quiet{opacity:.55}"
    ".fed-health{font-size:10px}"
    ".tone-good{color:var(--good-fg)}"
    ".tone-info{color:var(--info-fg)}"
    ".tone-warn{color:var(--warn-fg)}"
    ".tone-bad{color:var(--bad-fg)}"
    ".tone-neutral{color:var(--muted)}"
    ".fed-agent{display:flex;align-items:center;gap:8px;padding:6px 20px 6px 34px;"
      "color:var(--ink);min-width:0}"
    ".fed-agent .agent-name{flex:none}"
    ".fed-agent-state{font-size:12px;color:var(--muted);overflow:hidden;"
      "text-overflow:ellipsis;white-space:nowrap;min-width:0}"
    ".fed-presence{font-size:9px}"
    ".fed-task{display:flex;align-items:center;gap:8px;padding:4px 20px 4px 34px;"
      "color:var(--muted);min-width:0;text-decoration:none}"
    ".fed-weather{font-size:10px;color:var(--muted);letter-spacing:-1px}"
    ".fed-delivery{text-align:right;font-size:11px;color:var(--muted);padding:0 24px 4px}"
    ".call-line{display:flex;align-items:center;gap:12px;padding:8px 20px;"
      "background:var(--info-bg);color:var(--info-fg);font-size:13px}"
    ".call-line .call-text{flex:1;margin:0;min-width:0}"
    ".call-line a{color:inherit}"
    ".call-line .call-how{margin:0;font-size:13px;opacity:.75}"
    ".call-line form{margin:0}"
    ".call-notice{margin:0;padding:8px 20px;font-size:13px;color:var(--bad-fg)}"
    ".fed-banner{background:var(--info-bg);color:var(--info-fg);"
      "padding:8px 20px;font-size:13px}"
    ".agent-row{display:block;padding:9px 20px;text-decoration:none;"
      "color:var(--ink);border-left:2px solid transparent;"
      "transition:background 140ms}"
    ".agent-row:hover{background:var(--surface-2)}"
    ".agent-row.selected{background:var(--surface-2);"
      "border-left-color:var(--ink)}"
    ".agent-line{display:flex;align-items:center;gap:8px}"
    /*
     * The sidebar's own size for clawt_web_avatar() -- smaller than the
     * transcript's .msg-avatar, because a row of these runs down a list
     * a person scans quickly rather than sitting beside one message at a
     * time.
     */
    ".agent-face{display:inline-flex;align-items:center;"
      "justify-content:center;width:24px;height:24px;border-radius:50%;"
      "font-size:11px;font-weight:700;flex:0 0 auto;"
      "background:var(--neutral-bg);color:var(--neutral-fg)}"
    ".agent-name{font-weight:500;overflow:hidden;text-overflow:ellipsis;"
      "white-space:nowrap}"
    ".agent-meta{display:flex;align-items:center;gap:6px;margin-top:2px;"
      "flex-wrap:wrap}"
    /*
     * What the agent is for, under its name -- the line the GTK
     * sidebar has always drawn as a row subtitle and this client did
     * not draw at all.
     *
     * Clipped to two lines rather than one.  A description is a
     * sentence about what to ask this agent, and one line of a 280px
     * column cuts most of them before the verb; three would make a
     * fleet of ten longer than a screen, which is the complaint the
     * setting that hides this exists to answer.
     *
     * `min-width:0` on the row's flex child is what actually lets the
     * ellipsis happen: without it the text sets the column's width and
     * the sidebar scrolls sideways instead of clipping, which is the
     * same trap a wrapping label sets for a GtkScrolledWindow left at
     * POLICY_AUTOMATIC.
     */
    ".agent-desc{margin-top:3px;font-size:12px;line-height:1.35;"
      "color:var(--muted);min-width:0;overflow:hidden;"
      "display:-webkit-box;-webkit-box-orient:vertical;"
      "-webkit-line-clamp:2;line-clamp:2}"
    ".agent-waiting{margin-top:3px;font-size:12px;line-height:1.35;"
      "color:var(--warn-fg);min-width:0;overflow-wrap:anywhere}"
    /*
     * The roster's waiting mark (#198 #306): bold dots cycling '' . ..
     * ... .... every 300 ms, in a box four characters wide so nothing
     * beside it moves.  Steps, not a fade: five frames, like the other
     * clients.  The word inside is for a page read without this sheet.
     */
    ".roster-dots{display:inline-block;width:4ch;flex:none;font-weight:700;"
      "color:var(--warn-fg);text-align:left;line-height:1}"
    ".roster-dots-text{position:absolute;width:1px;height:1px;overflow:hidden;"
      "clip:rect(0 0 0 0);white-space:nowrap}"
    ".roster-dots::after{content:'';"
      "animation:roster-dots 1.5s step-end infinite}"
    "@keyframes roster-dots{0%{content:''}20%{content:'.'}"
      "40%{content:'..'}60%{content:'...'}80%{content:'....'}}"
    "@media (prefers-reduced-motion:reduce){"
      ".roster-dots::after{animation:none;content:'...'}}"
    ".dot{width:7px;height:7px;border-radius:9999px;flex:none}"
    ".dot-good{background:var(--good-fg)}"
    ".dot-warn{background:var(--warn-fg)}"
    ".dot-bad{background:var(--bad-fg)}"
    ".dot-neutral{background:var(--muted);opacity:.5}"

    /* ── Badges ── */
    ".badge{display:inline-block;padding:1px 7px;border-radius:9999px;"
      "font-size:10px;letter-spacing:0.06em;text-transform:uppercase;"
      "font-weight:600;white-space:nowrap;font-family:var(--sans)}"
    ".badge-neutral{background:var(--neutral-bg);color:var(--neutral-fg)}"
    ".badge-good{background:var(--good-bg);color:var(--good-fg)}"
    ".badge-warn{background:var(--warn-bg);color:var(--warn-fg)}"
    ".badge-bad{background:var(--bad-bg);color:var(--bad-fg)}"
    ".badge-info{background:var(--info-bg);color:var(--info-fg)}"

    /* ── Cards ── */
    ".card{background:var(--surface);border:1px solid var(--line);"
      "border-radius:var(--radius);padding:24px;margin-bottom:20px}"
    ".card-title{font-family:var(--serif);font-size:17px;margin:0 0 2px;"
      "letter-spacing:-0.02em;line-height:1.25}"
    ".card-sub{color:var(--muted);font-size:13px;margin:0 0 16px}"
    ".card-body>*:last-child{margin-bottom:0}"
    /*
     * min(20rem,100%) rather than 20rem: in minmax() a bare length is
     * a hard floor, so auto-fit refuses to take a track below it and
     * the track overflows its container instead of shrinking.  The
     * desktop behaviour is unchanged -- 20rem wins whenever there is
     * room for it.
     */
    ".grid{display:grid;gap:20px;grid-template-columns:repeat(auto-fit,minmax(min(20rem,100%),1fr))}"
    "h2.section{font-family:var(--serif);font-size:22px;margin:0 0 4px;"
      "letter-spacing:-0.025em;line-height:1.15}"
    ".lede{color:var(--muted);margin:0 0 24px;max-width:44rem}"
    /* the Fleet page: the period's total, and fourteen days as bars */
    /* plan allowances: a meter per window, filled for what is left */
    ".limits{display:flex;flex-direction:column;gap:14px;margin:8px 0 28px}"
    ".limits-head{display:flex;align-items:center;justify-content:space-between;gap:12px}"
    ".limits-title{font-size:1.15rem;font-weight:700;margin:0}"
    ".limit-card{border:1px solid var(--line);border-radius:var(--radius);padding:14px 16px;"
    "display:flex;flex-direction:column;gap:4px;background:var(--surface)}"
    /* clawt_web_text() is a <p>; its page margin would triple every row */
    ".limit-card p{margin:0}"
    ".limit-card .list-item-head{padding:0}"
    ".limit-window{display:grid;grid-template-columns:minmax(0,9rem) minmax(0,1fr) "
    "minmax(0,11rem);align-items:center;gap:12px;padding-top:6px}"
    ".limit-label{font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
    ".limit-figures{text-align:right}"
    ".limit-value{font-weight:700}"
    ".meter{height:10px;border-radius:5px;background:var(--neutral-bg);overflow:hidden}"
    ".meter>span{display:block;height:100%;border-radius:5px;background:var(--info-fg);"
    "transition:width .4s ease}"
    ".meter-good>span{background:var(--good-fg)}"
    ".meter-warn>span{background:var(--warn-fg)}"
    ".meter-bad>span{background:var(--bad-fg)}"
    ".meter-none{visibility:hidden}"
    "@media (max-width:640px){.limit-window{grid-template-columns:minmax(0,1fr) minmax(0,auto)}"
    ".limit-window .meter{grid-column:1/-1;grid-row:2}}"
    ".fleet-usage-total{font-size:1.5rem;font-weight:700;margin:8px 0 2px}"
    ".fleet-usage-strip{font-size:1.4rem;letter-spacing:2px;line-height:1.2;margin-bottom:12px}"
    /*
     * The Spend page.  Every colour of a mark comes from the library's
     * chart model, inline; everything else -- the boxes, the grid, the
     * text -- is a token here, so light, dark and the palettes all hold.
     * Figures are tabular and right-aligned so a column of costs reads
     * down; marks are thin and rounded at their data end only.
     */
    ".spend{display:flex;flex-direction:column;gap:18px}"
    ".spend p{margin:0}"
    ".spend-controls{display:flex;flex-wrap:wrap;gap:8px 20px;align-items:center;"
      "justify-content:space-between}"
    ".spend-filter{display:flex;gap:12px;align-items:center;font-size:13px}"
    ".spend-filter-label{font-weight:600}"
    ".spend-filter-clear{color:var(--info-fg)}"
    ".spend-cards{display:grid;gap:12px;"
      "grid-template-columns:repeat(auto-fit,minmax(min(11rem,100%),1fr))}"
    ".spend-card{background:var(--surface);border:1px solid var(--line);"
      "border-radius:var(--radius);padding:14px 16px;display:flex;"
      "flex-direction:column;gap:2px;min-width:0}"
    ".spend-card-label{color:var(--muted);font-size:12px;letter-spacing:.04em;"
      "text-transform:uppercase;font-weight:600}"
    ".spend-card-value{font-size:1.6rem;font-weight:700;letter-spacing:-.02em;"
      "font-variant-numeric:tabular-nums;color:var(--ink)}"
    ".spend-card-detail{color:var(--muted);font-size:12.5px;overflow-wrap:anywhere}"
    ".spend-box{background:var(--surface);border:1px solid var(--line);"
      "border-radius:var(--radius);padding:16px 18px;display:flex;"
      "flex-direction:column;gap:10px;min-width:0}"
    ".spend-box-title{font-weight:700;font-size:1.02rem}"
    ".spend-box-note{color:var(--muted);font-size:12.5px}"
    /* the trend: scrolls sideways only when a long period needs it */
    ".spend-trend-scroll{overflow-x:auto}"
    ".spend-trend-svg{display:block;width:100%;min-width:30rem;height:auto}"
    ".spend-grid{stroke:var(--line);stroke-width:1;stroke-dasharray:2 3}"
    ".spend-base{stroke:var(--line-strong);stroke-width:1}"
    ".spend-tick,.spend-day-label{fill:var(--muted);font-size:11px;"
      "font-family:var(--sans);font-variant-numeric:tabular-nums}"
    ".spend-hit{fill:transparent}"
    ".spend-day:hover .spend-hit{fill:var(--surface-2)}"
    /* a 1px surface seam between stacked segments, and a dim for the
     * series a highlight is not on */
    ".spend-seg{stroke:var(--surface);stroke-width:1;transition:opacity 160ms}"
    ".spend-seg.is-dim{opacity:.22}"
    ".spend-dot{fill:var(--line-strong)}"
    ".spend-dot-unpriced{fill:var(--surface);stroke:var(--muted);stroke-width:1}"
    ".spend-legend{display:flex;flex-wrap:wrap;gap:6px 14px;font-size:12.5px}"
    ".spend-legend-item{display:inline-flex;align-items:center;gap:6px;"
      "color:var(--ink-2);text-decoration:none;padding:2px 6px;"
      "border-radius:var(--radius-sm)}"
    "a.spend-legend-item:hover{background:var(--surface-2)}"
    ".spend-legend-item[aria-current]{background:var(--surface-2);font-weight:600}"
    ".spend-chip{display:inline-block;width:10px;height:10px;border-radius:3px;"
      "background:var(--muted);flex:none}"
    /* a row: chip, label, cost, share; its bar on a line of its own */
    ".spend-rows{display:flex;flex-direction:column;gap:2px}"
    ".spend-row{display:grid;grid-template-columns:auto minmax(0,1fr) auto 3.2rem;"
      "grid-template-rows:auto auto;align-items:center;gap:4px 10px;"
      "padding:8px 8px;border-radius:var(--radius-sm);color:var(--ink);"
      "text-decoration:none}"
    "a.spend-row:hover{background:var(--surface-2)}"
    ".spend-row[aria-current]{background:var(--surface-2)}"
    ".spend-row>.spend-chip{grid-column:1;grid-row:1}"
    ".spend-row-main{grid-column:2;grid-row:1;display:flex;flex-direction:column;min-width:0}"
    ".spend-row-label{font-weight:600;overflow:hidden;text-overflow:ellipsis;"
      "white-space:nowrap;color:var(--ink);text-decoration:none}"
    "a.spend-row-label:hover{text-decoration:underline}"
    ".spend-row-sub{color:var(--muted);font-size:12px;overflow:hidden;"
      "text-overflow:ellipsis;white-space:nowrap}"
    ".spend-row-cost,.spend-row-share{grid-row:1;text-align:right;"
      "font-variant-numeric:tabular-nums;white-space:nowrap}"
    ".spend-row-cost{grid-column:3;font-weight:600}"
    ".spend-row-share{grid-column:4;color:var(--muted);font-size:12.5px}"
    ".spend-track{grid-column:2/-1;grid-row:2;height:8px;border-radius:4px;"
      "background:var(--surface-2);overflow:hidden;display:block}"
    ".spend-fill{display:block;height:100%;border-radius:0 4px 4px 0;"
      "background:var(--muted);min-width:0}"
    /* agents x tags: the agent's own length, split by its tags */
    ".spend-stack{display:flex;height:100%;gap:1px;overflow:hidden;"
      "border-radius:0 4px 4px 0;background:none}"
    ".spend-stack-part{display:block;height:100%;flex:none}"
    /* UpSet: the dots take the chip's column and the label's place moves over */
    ".spend-set{grid-template-columns:auto minmax(0,1fr) auto 3.2rem}"
    ".spend-set-dots{grid-column:1;grid-row:1/3;display:block}"
    ".spend-set>.spend-row-label{grid-column:2;grid-row:1}"
    ".spend-set-on{stroke:var(--surface);stroke-width:1}"
    ".spend-set-off{fill:var(--line)}"
    ".spend-set-line{stroke:var(--muted);stroke-width:2}"
    /* the library's notes are a line per condition */
    ".spend>.notice{white-space:pre-line}"
    ".spend-foot{font-size:12.5px}"
    ".spend-foot a{color:var(--info-fg)}"
    "@media (max-width:640px){.spend-card-value{font-size:1.3rem}"
      ".spend-box{padding:12px}.spend-controls{flex-direction:column;align-items:stretch}}"
    /*
     * The Schedule page.  A grid of day cells with the upcoming runs
     * beside it; both stack on a narrow screen.  A card that has not
     * happened yet is dimmed rather than recoloured, because the badge
     * already carries the status and a second colour would fight it.
     */
    ".board-switch{margin:0 0 10px}"
    ".board-bar{align-items:center;margin:0 0 10px}"
    ".board-head{border:1px solid var(--line);border-radius:var(--radius-sm);padding:8px 10px;margin:0 0 12px}"
    ".board-head-line,.board-counts{display:flex;flex-wrap:wrap;align-items:center;gap:8px}"
    ".board-agent{font-weight:600}"
    ".board-step,.board-note,.board-repo,.board-elapsed,.board-cost,.board-pos,.board-phase,.board-current{color:var(--muted);font-size:.8rem}"
    ".board-count{font-size:.8rem;font-variant-numeric:tabular-nums}"
    ".board-cols{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(220px,100%),1fr));gap:10px;align-items:start}"
    ".board-col{background:var(--surface-2);border-radius:var(--radius-sm);padding:8px;min-width:0}"
    ".board-col-blocked{border:1px solid var(--bad-fg)}"
    ".board-col-head{display:flex;justify-content:space-between;align-items:center;margin:0 0 6px}"
    ".board-col-title{font-weight:600;font-size:.85rem}"
    ".board-toggle{font-size:.75rem}"
    ".board-card{background:var(--surface);border:1px solid var(--line);border-left-width:3px;"
      "border-radius:var(--radius-sm);padding:6px 8px;margin:0 0 6px;display:flex;flex-direction:column;gap:3px;min-width:0;overflow-wrap:anywhere}"
    ".board-card-good{border-left-color:var(--good-fg)}"
    ".board-card-bad{border-left-color:var(--bad-fg)}"
    ".board-card-warn{border-left-color:var(--warn-fg)}"
    ".board-card-info{border-left-color:var(--info-fg)}"
    ".board-quiet{border-style:dashed}"
    ".board-title{font-weight:600}"
    ".board-meta{display:flex;flex-wrap:wrap;gap:6px;align-items:center}"
    ".board-block{font-size:.8rem;color:var(--bad-fg)}"
    ".board-review{font-size:.8rem}"
    ".board-chips{display:flex;flex-wrap:wrap;gap:4px}"
    ".board-chip{font-size:.75rem;border-radius:9999px;padding:1px 7px;background:var(--neutral-bg);color:var(--neutral-fg);text-decoration:none}"
    ".board-chip-good{background:var(--good-bg);color:var(--good-fg)}"
    ".board-chip-bad{background:var(--bad-bg);color:var(--bad-fg)}"
    ".board-chip-warn{background:var(--warn-bg);color:var(--warn-fg)}"
    ".board-chip-info{background:var(--info-bg);color:var(--info-fg)}"
    ".board-lanes{margin-top:14px;display:flex;flex-direction:column;gap:6px}"
    ".board-lane{display:flex;flex-wrap:wrap;gap:8px;align-items:center}"
    ".board-timeline{width:100%;height:auto;font-size:11px}"
    ".tl-label{fill:var(--ink)}"
    ".tl-chip{fill:var(--muted)}"
    ".tl-axis{fill:var(--muted);text-anchor:middle}"
    ".tl-grid{stroke:var(--line);stroke-width:1}"
    ".tl-now{stroke:var(--bad-fg);stroke-width:2}"
    ".tl-now-label{fill:var(--bad-fg);font-weight:600}"
    ".tl-s{fill:var(--neutral-fg);opacity:.5}"
    ".tl-s-running,.tl-s-review{fill:var(--info-fg);opacity:1}"
    ".tl-s-completed{fill:var(--good-fg);opacity:1}"
    ".tl-s-failed,.tl-s-cancelled{fill:var(--bad-fg);opacity:1}"
    ".tl-s-blocked,.tl-s-stalled{fill:var(--warn-fg);opacity:1}"
    ".tl-p{fill:var(--ink);opacity:.45}"
    ".sched-bar{display:flex;flex-wrap:wrap;gap:8px;align-items:center;margin:8px 0}"
    ".sched-range{font-weight:600;margin:4px 0 0}"
    ".sched-zone{color:var(--muted);font-size:.85rem;margin:0 0 8px}"
    ".sched-filters{display:flex;flex-wrap:wrap;gap:8px;align-items:flex-end;margin:0 0 12px}"
    ".sched-layout{display:grid;grid-template-columns:minmax(0,1fr) 280px;gap:16px;align-items:start}"
    ".sched-grid{display:grid;gap:6px}"
    ".sched-grid-day{grid-template-columns:minmax(0,1fr)}"
    ".sched-grid-week,.sched-grid-month{grid-template-columns:repeat(7,minmax(0,1fr))}"
    ".sched-day{border:1px solid var(--line);border-radius:var(--radius-sm);padding:6px;"
      "background:var(--surface);min-height:64px}"
    ".sched-today{border-color:var(--info-fg)}"
    ".sched-outside{opacity:.55}"
    ".sched-day-head{font-size:.8rem;font-weight:600;margin:0 0 4px}"
    ".sched-day-head a{color:inherit}"
    ".sched-card{background:var(--surface-2);border-radius:var(--radius-sm);padding:4px 6px;"
      "margin-bottom:4px;font-size:.8rem;overflow-wrap:anywhere}"
    ".sched-card a.sched-line{color:inherit;text-decoration:none}"
    ".sched-line{display:flex;flex-wrap:wrap;align-items:center;gap:4px}"
    ".sched-future{opacity:.6}"
    ".sched-time{color:var(--muted);font-variant-numeric:tabular-nums}"
    ".sched-title{font-weight:600}"
    ".sched-sub,.sched-note{display:block;color:var(--muted);font-size:.75rem}"
    ".sched-face{display:inline-flex;align-items:center;justify-content:center;"
      "width:16px;height:16px;border-radius:50%;overflow:hidden;flex:none;font-size:.6rem}"
    ".sched-mark{font-size:.7rem}"
    ".sched-more,.sched-expand{font-size:.75rem}"
    ".sched-runs{margin:4px 0 0 8px}"
    ".sched-unscheduled{margin-top:16px}"
    "@media (max-width:900px){.sched-layout{grid-template-columns:minmax(0,1fr)}}"
    /* The conditional routine builder: a tree drawn as nested boxes. */
    ".rb-node{border:1px solid var(--line);border-left:3px solid var(--line-strong);"
      "border-radius:var(--radius-sm);padding:10px 12px;margin:8px 0}"
    ".rb-children{margin-left:8px}"
    ".rb-head{display:flex;gap:12px;flex-wrap:wrap}"
    ".rb-field{margin:6px 0}"
    ".rb-line{display:flex;gap:10px;align-items:center;flex-wrap:wrap;margin:6px 0}"
    ".rb-table{border-collapse:collapse;width:100%}"
    ".rb-table th,.rb-table td{text-align:left;padding:4px 8px;vertical-align:top;"
      "overflow-wrap:anywhere}"
    ".rb-table pre{white-space:pre-wrap;margin:4px 0 0}"
    "@media (max-width:700px){.sched-grid-week,.sched-grid-month{grid-template-columns:minmax(0,1fr)}}"
    ".browser-line{margin:8px 0;overflow-wrap:anywhere}"
    ".browser-frame{overflow:auto;max-height:80vh;border:1px solid var(--line);border-radius:6px}"
    ".browser-frame input{display:block;max-width:none;border:0;padding:0;cursor:crosshair}"

    /* ── Rows ── */
    ".row{display:flex;align-items:baseline;justify-content:space-between;"
      "gap:16px;padding:10px 0;border-bottom:1px solid var(--line)}"
    ".row:last-child{border-bottom:0}"
    ".row-title{color:var(--ink-2)}"
    ".row-value{color:var(--muted);font-family:var(--mono);font-size:var(--mono-size);"
      "text-align:right;word-break:break-word}"
    ".list{border:1px solid var(--line);border-radius:var(--radius);"
      "background:var(--surface);overflow:hidden}"
    ".list-item{padding:14px 18px;border-bottom:1px solid var(--line)}"
    ".list-item:last-child{border-bottom:0}"
    ".list-item-head{display:flex;align-items:center;gap:10px;flex-wrap:wrap}"
    ".list-item-title{font-weight:500}"
    ".list-item-sub{color:var(--muted);font-size:13px;margin-top:3px}"

    /* ── Empty ── */
    ".empty{border:1px dashed var(--line-strong);border-radius:var(--radius);"
      "padding:28px;text-align:center;color:var(--muted);background:none}"
    ".empty-title{color:var(--ink-2);margin:0 0 6px}"
    ".empty-detail{font-size:13px;margin:0;max-width:34rem;"
      "margin-left:auto;margin-right:auto}"

    /* ── Controls ── */
    ".btn{font:inherit;font-size:13px;padding:7px 14px;border-radius:var(--radius-sm);"
      "border:1px solid var(--line-strong);background:var(--surface);"
      "color:var(--ink);cursor:pointer;transition:background 160ms,transform 90ms;"
      "text-decoration:none;display:inline-block;line-height:1.4}"
    ".btn:hover{background:var(--surface-2)}"
    ".btn:active{transform:scale(.98)}"
    ".btn-primary{background:var(--ink);color:var(--canvas);border-color:var(--ink)}"
    ".btn-primary:hover{background:var(--ink-2);border-color:var(--ink-2)}"
    ".btn-danger{color:var(--bad-fg);border-color:var(--bad-fg)}"
    ".btn-danger:hover{background:var(--bad-bg)}"
    ".btn:disabled{opacity:.45;cursor:default}"
    ".btn-row{display:flex;gap:8px;flex-wrap:wrap;align-items:center}"

    /*
     * The fallback editor: each entry set apart, so which provider,
     * model and account belong together -- and which entry a button
     * moves -- is read off the page rather than counted.
     */
    ".fallback-entry{border-top:1px solid var(--line);padding-top:12px;"
    "margin-top:12px}"
    ".fallback-state{display:flex;gap:8px;align-items:baseline;flex-wrap:wrap;"
    "margin:4px 0 8px}"

    /*
     * The Computer page's four tabs.
     *
     * A row of links rather than a control, so each of them is a real
     * URL somebody can paste -- which is the whole reason the sub-view
     * is in the path rather than in a cookie.
     */
    ".subnav{display:flex;gap:4px;flex-wrap:wrap;"
      "margin:0 0 12px;border-bottom:1px solid var(--line)}"
    /*
     * The section's row sits in the content column rather than inside a
     * padded view, so it brings the topbar's own inset with it and no
     * bottom margin -- the page under it supplies that.
     */
    ".section-subnav{margin:0;padding:0 24px;background:var(--surface)}"
    ".subnav-tab{padding:6px 12px;border-radius:6px 6px 0 0;"
      "text-decoration:none;color:var(--ink-2);font-size:.9rem}"
    ".subnav-tab[aria-current=page]{color:var(--ink);"
      "background:var(--surface-2);font-weight:600}"

    /*
     * The screen preview.
     *
     * The picture keeps its own pixels and the box scrolls, rather than
     * the image being scaled to fit: a coordinate measured on a scaled
     * picture is a coordinate scaled by a factor nobody stated, and the
     * click that follows it lands somewhere else. `overflow-x` on the
     * frame is what keeps the page itself from scrolling sideways.
     */
    ".screen-frame{overflow:auto;max-height:60vh;border-radius:8px;"
      "border:1px solid var(--line);background:var(--surface-2);"
      "margin-bottom:8px}"
    ".screen-image{display:block}"
    ".screen-input{margin-top:12px}"
    /*
     * A decision's options, one per line and read from the left.
     *
     * An option is a sentence rather than a verb, so a row of them wraps
     * into a block with no left edge to come back to. Stacked and
     * left-aligned they read as the list of choices they are, which is
     * how the GTK client draws them too.
     */
    ".decision-options{display:flex;flex-direction:column;gap:8px;"
      "align-items:stretch;margin-bottom:12px}"
    ".decision-options .btn{text-align:left;white-space:normal}"
    /*
     * The same decision, inline in the chat it was asked from: framed so
     * it reads as a question waiting rather than as one more message,
     * and inset to the message column so it does not claim the avatar
     * gutter.  Settled, it quietens -- the outcome is history.
     */
    ".decision-inline{border:1px solid var(--line);border-radius:8px;"
      "background:var(--surface-2);padding:10px 12px;margin:8px 0 8px 52px}"
    ".decision-inline .decision-options{margin:8px 0}"
    ".decision-inline-settled{opacity:0.85}"
    /*
     * The Matrix verification prompt (VENTURE #716): a dialog over the
     * page, fixed, so whatever page is open the emoji are in front of
     * the person.  The emoji are large -- they are compared across a
     * room, against another screen -- in a grid of seven, each over its
     * name.  The spinner is CSS alone: no script, nothing fetched.
     */
    ".verify-backdrop{position:fixed;inset:0;z-index:60;display:flex;"
      "align-items:center;justify-content:center;"
      "background:rgba(0,0,0,0.45)}"
    ".verify-prompt{position:static;max-width:640px;width:calc(100% - 32px);"
      "max-height:calc(100vh - 32px);overflow:auto;border:1px solid var(--line);"
      "border-radius:12px;background:var(--surface);color:var(--ink);"
      "padding:20px 22px;box-shadow:0 12px 40px rgba(0,0,0,0.35)}"
    ".verify-heading{font-size:16px;margin:0 0 8px}"
    ".verify-flow+.verify-flow,.verify-outcome+.verify-flow{"
      "border-top:1px solid var(--line);margin-top:16px;padding-top:16px}"
    ".verify-emoji{display:grid;grid-template-columns:repeat(7,minmax(0,1fr));"
      "gap:8px;margin:14px 0}"
    ".verify-emoji-cell{display:flex;flex-direction:column;align-items:center;"
      "gap:4px;text-align:center}"
    ".verify-symbol{font-size:40px;line-height:1.1}"
    ".verify-name{font-size:12px;color:var(--muted);overflow-wrap:anywhere}"
    ".verify-decimals{font-family:var(--mono);color:var(--muted)}"
    ".verify-outcome-text{font-weight:600}"
    ".verify-spinner{display:inline-block;width:16px;height:16px;"
      "border:2px solid var(--line-strong);border-top-color:var(--ink);"
      "border-radius:50%;animation:verify-spin 0.9s linear infinite;"
      "vertical-align:middle;margin-right:6px}"
    "@keyframes verify-spin{to{transform:rotate(360deg)}}"
    ".verify-action{display:inline}"
    "@media (max-width:560px){.verify-emoji{"
      "grid-template-columns:repeat(4,minmax(0,1fr))}"
      ".verify-symbol{font-size:32px}}"
    ".field{margin-bottom:16px}"
    ".field>label{display:block;font-size:12px;letter-spacing:0.02em;"
      "color:var(--muted);margin-bottom:5px}"
    "input[type=text],input[type=password],input[type=number],textarea,select{"
      "width:100%;font:inherit;font-size:13.5px;padding:8px 10px;"
      "border:1px solid var(--line-strong);border-radius:var(--radius-sm);"
      "background:var(--surface);color:var(--ink)}"
    "textarea{font-family:var(--mono);font-size:var(--mono-size);resize:vertical}"
    "input:focus,textarea:focus,select:focus{outline:2px solid var(--info-fg);"
      "outline-offset:-1px}"
    ".field-check{display:flex;gap:10px;align-items:flex-start;"
      "margin-bottom:16px}"
    ".field-check input{margin-top:4px;flex:none;width:auto}"
    ".field-check .check-sub{color:var(--muted);font-size:12.5px;margin:2px 0 0}"
    ".field-inline{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(12rem,100%),1fr));"
      "gap:0 16px}"
    /*
     * A trigger's payload conditions: path, the word, value -- one line
     * each, the two boxes sharing the width, wrapping under each other
     * only when the column is too narrow for both.
     */
    ".cond-line{display:grid;grid-template-columns:minmax(0,1fr) auto minmax(0,1fr);"
      "gap:8px;align-items:center;margin-bottom:8px}"
    ".cond-word{color:var(--muted);font-size:12.5px}"
    ".cond-out{margin:4px 0 16px}"
    ".cond-out .row{font-size:13px}"

    /*
     * Files an agent sent.  Images inline, at a size that is worth
     * looking at without taking the whole column; anything else as a
     * link, because a browser rendering a file a model produced in this
     * origin is how a transcript becomes a script.
     */
    ".attachments{display:flex;flex-wrap:wrap;gap:8px;margin-top:8px;"
      "margin-left:var(--chat-gutter)}"
    ".msg-self .attachments{margin-left:0;justify-content:flex-end}"
    ".attachment-image{max-width:100%;max-height:20rem;border-radius:"
      "var(--radius-sm);border:1px solid var(--line);display:block}"
    ".attachment-file{display:inline-block;padding:6px 12px;font-size:12px;"
      "border:1px solid var(--line);border-radius:var(--radius-sm);"
      "background:var(--surface-2);text-decoration:none}"
    "@media (max-width:26rem){.attachments{margin-left:0}}"

    /* ── Alerts ── */
    /*
     * Three tiers, two of them coloured.  If everything carries a
     * colour, colour stops meaning anything -- and routine entries are
     * the majority the moment the filter widens, so making them quiet is
     * what keeps the loud ones loud.  Severity is carried by weight and
     * container as much as by hue, which is what makes it survive a
     * colourblind reader and a Catppuccin palette alike.
     */
    ".alert-row{display:flex;flex-direction:column;gap:4px;"
      "margin-bottom:10px}"
    ".alert-error,.alert-notice{border:1px solid var(--line);"
      "border-radius:var(--radius);background:var(--surface);"
      "padding:12px 16px}"
    ".alert-error{border-left:3px solid var(--bad-fg)}"
    ".alert-notice{border-left:3px solid var(--info-fg)}"
    /* Unread is a bar, not a colour: it has to survive the tier's own. */
    ".alert-unread{box-shadow:inset 3px 0 0 var(--info-fg)}"
    ".alert-routine{font-size:12px;color:var(--muted);padding:2px 0;"
      "margin-bottom:2px}"
    ".alert-routine .alert-text{display:inline}"
    ".alert-text{white-space:pre-wrap;word-wrap:break-word}"
    ".alert-meta{display:flex;gap:8px;align-items:center;font-size:11px}"
    ".alert-agent{color:var(--info-fg);text-decoration:none}"
    ".alert-agent:hover{text-decoration:underline}"

    /* ── Chat ── */
    ".chat{display:flex;flex-direction:column;height:100%;min-height:0}"
    /*
     * `scrollbar-gutter` on both, and the composer made a scroll
     * container purely so it has a gutter to reserve.
     *
     * The measure is a share of the window now, and a percentage
     * resolves against each element's own containing block -- so a
     * classic scrollbar appearing in the transcript took 15px off the
     * column while the composer, which never scrolls, kept all of it.
     * Measured in a real browser at 1280px: the transcript's column
     * came out 431.09px against the composer's 444.59, a 13.5px step
     * between the words and the box you type them into, and it
     * appeared the moment a conversation grew past one screen.  With a
     * fixed column both were capped at the same number and the
     * scrollbar showed only as a few pixels of centring; a share turns
     * it into a width.
     *
     * Reserving on both sides is what makes them equal, and reserving
     * it *always* is what stops the column stepping sideways the first
     * time a conversation runs past the fold.  Measured at 0.00px
     * difference in width and in left edge, scrolling and not.
     *
     * A browser with overlay scrollbars reserves nothing for either and
     * the pair were already equal; this costs it nothing.
     */
    ".transcript{flex:1;overflow-y:auto;scrollbar-gutter:stable;"
      "padding:28px 32px;min-height:0}"
    /*
     * The measure, whatever unit the reader chose it in.
     *
     * The token is a share of the window by default, so the column
     * grows with the display rather than leaving a wide one two thirds
     * empty.  The numbers behind the old fixed column are still worth
     * recording, because they are what a reader picking `ch` is
     * choosing between: 52rem rendered 117 characters a line at this
     * font and 40rem rendered 89, taken from the browser's own text
     * metrics rather than estimated, against a comfortable 45 to 90 for
     * continuous prose.
     */
    ".transcript-inner{max-width:var(--chat-measure);margin:0 auto}"
    /*
     * What the agent is doing right now, at the live end.  Set in the
     * dim text colour and one step down in size, because these are not
     * the answer -- drawing them in the same voice as a reply is how a
     * half-finished tool call gets read as one.
     *
     * Only a failure is coloured.  A colour on every row is a colour
     * that has stopped meaning anything, which is the argument the
     * alert tiers already make.
     */
    ".turn-steps{display:flex;flex-direction:column;gap:.15rem;"
    "margin:.5rem 0 .25rem}"
    ".turn-step{margin:0;font-size:.85rem;color:var(--muted);"
    "line-height:1.45}"
    /* First-reply rescue: a card under the live steps (web-rescue.c). */
    ".rescue-card{border:1px solid var(--line);border-radius:var(--radius);"
    "padding:.6rem .75rem;margin:.5rem 0;background:var(--surface-2)}"
    ".rescue-card .row-actions{display:flex;flex-wrap:wrap;gap:.5rem;"
    "margin:.4rem 0}"
    /*
     * The step text can be a whole command line, so it wraps rather
     * than widening its container.  A wrapping element still reports
     * its unwrapped width as its natural one, and one long preview
     * would otherwise make the conversation scroll sideways.
     */
    ".turn-step{overflow-wrap:anywhere}"
    ".turn-step.bad{color:var(--bad-fg)}"
    /*
     * A trimmed result: the agent saw part of what a tool returned, so
     * it reads as a warning beside the tool calls.
     */
    ".turn-step.trimmed-notice{color:var(--warn-fg);background:"
    "var(--warn-bg);border-radius:6px;padding:.15rem .5rem}"
    /*
     * An MCP app: a card in the transcript, closed until opened; the
     * frame has a border so its edge is the sandbox's edge, visibly.
     */
    ".app-card{border:1px solid var(--line-strong);border-radius:8px;"
    "padding:.4rem .6rem;color:var(--ink)}"
    ".app-card .app-title{margin:0 0 .3rem;font-weight:600}"
    ".app-body{display:flex;flex-direction:column;gap:.3rem;"
    "align-items:flex-start}"
    ".app-frame{display:flex;flex-direction:column;gap:.3rem;width:100%}"
    ".app-view{width:100%;min-height:120px;height:360px;border:1px solid "
    "var(--line-strong);border-radius:6px;background:#fff}"
    /*
     * A run of tool calls opens to the commands in it.  The marker is
     * the only affordance saying so, so it keeps the pointer cursor and
     * the summary stays on one line -- a wrapped summary makes the
     * triangle look like it belongs to the second line.
     */
    ".turn-run{margin:0}"
    ".turn-run>summary{cursor:pointer;font-size:.85rem;color:var(--muted);"
    "list-style-position:outside}"
    ".turn-run.bad>summary{color:var(--bad-fg)}"
    /*
     * The commands themselves: monospace because they are command
     * lines, and each on its own line so a long one wraps rather than
     * widening the conversation.
     */
    ".turn-run-cmd{margin:.1rem 0 .1rem 1rem;font-family:var(--mono);"
    "font-size:.8rem;color:var(--muted);overflow-wrap:anywhere}"
    ".turn-run-cmd.bad{color:var(--bad-fg)}"
    /*
     * A run is consecutive messages from one sender: one header, tight
     * spacing inside, a bigger gap between runs.  That grouping is what
     * makes a stack of paragraphs read as a conversation, and it is the
     * one thing here the GTK client and this one had to agree about --
     * so where a run *begins* is decided in libclawt and only the
     * spacing is decided here.
     */
    ".msg{animation:rise 420ms cubic-bezier(.16,1,.3,1)}"
    ".msg.run-start{margin-top:var(--chat-run-gap)}"
    /*
     * 24, not 6.
     *
     * Measured at the default font: a line is 18px and a markdown
     * paragraph break is one blank line, so a new *message* used to be
     * separated by a third of what separates two paragraphs of one
     * message -- three turns reading as one message with tight
     * paragraphs.  18 / 24 / 30 are even 6px steps, and the window was
     * 19 to 29: at 30 a message reads as a new run and the grouping
     * carries nothing.
     */
    ".msg.run-cont{margin-top:var(--chat-msg-gap);position:relative}"
    /*
     * And the time in the gutter, which is the half space cannot carry.
     * Absolutely placed into the avatar's column so it costs no width
     * that was not already reserved.
     */
    ".msg-time{position:absolute;left:0;top:0;width:var(--chat-gutter);"
      "font-size:11px;color:var(--muted);line-height:1.5;"
      /*
       * Right-aligned on the avatar's edge, with tabular figures, so a
       * column of them is one straight rail rather than ragged on both
       * sides. 36px gutter less the 28px avatar is the 8px gap beside
       * it, so the digits end where the avatar ends.
       *
       * The same convention as the GTK transcript, which arrives at it
       * from the other direction -- an overlay child there, absolute
       * positioning here, both so the time costs no width that was not
       * already reserved. Two clients drawing one kind of content
       * differently is the drift `make parity` cannot see.
       */
      "text-align:right;padding-right:8px;"
      "font-variant-numeric:tabular-nums}"
    "@media (max-width:26rem){.msg-time{display:none}}"
    ".transcript-inner>.msg:first-child{margin-top:0}"
    "@keyframes rise{from{opacity:0;transform:translateY(8px)}"
      "to{opacity:1;transform:none}}"
    /*
     * The run header: face, name, time.  Not uppercased any more -- a
     * name set in small caps reads as metadata about a message rather
     * than as a person saying something.
     */
    ".change-note{display:flex;gap:8px;align-items:flex-start;"
    "margin:4px 0 4px 44px;font-size:12px;color:var(--muted);"
    "white-space:pre-line}"
    ".change-note .change-icon{flex:none}"
    ".msg-who{display:flex;align-items:center;gap:8px;font-size:13px;"
      "color:var(--ink-2);margin-bottom:3px;font-weight:600}"
    /*
     * Half again the 28px it was, matching the GTK transcript's own
     * step from 32 to 48.  A face here is looked at rather than
     * scanned past -- the sidebar's 24px is a locator in a list -- and
     * at 28 a photograph in a circle reads as a coloured dot with
     * something in it.
     *
     * The gutter under it is unchanged on purpose: `.msg-body`'s
     * indent is the *text* column, and it was already wider than the
     * old face.
     */
    ".msg-avatar{display:inline-flex;align-items:center;"
      "justify-content:center;width:42px;height:42px;border-radius:50%;"
      "font-size:16px;font-weight:700;flex:0 0 auto;"
      "background:var(--neutral-bg);color:var(--neutral-fg)}"
    /*
     * A face with a real picture behind it opens that picture; one
     * showing initials does not, so the cursor only changes where
     * there is something to enlarge.  Offering it on every agent would
     * be an affordance that answers nothing on most of them, which is
     * how a control teaches people not to press it.
     */
    ".avatar-zoom{display:inline-flex;padding:0;border:0;background:none;"
      "cursor:zoom-in;flex:0 0 auto;border-radius:50%}"
    ".avatar-zoom:focus-visible{outline:2px solid var(--info-fg);"
      "outline-offset:2px}"
    /*
     * The window a click opens.
     *
     * A fixed overlay driven by one delegated handler rather than a
     * `:target` lightbox per face: a run header is emitted once per run,
     * so a conversation with thirty turns from one agent would repeat
     * the same element id thirty times.
     *
     * The picture inside is the same `/a/:id/avatar` the face already
     * loaded, so opening it fetches nothing -- which is what keeps this
     * honest on a tailnet with no route out.  `max-*` rather than a
     * size: a small picture is shown at its own size instead of being
     * blown up to fill the screen, the same rule the GTK window
     * follows through GTK_CONTENT_FIT_SCALE_DOWN.
     */
    "#avatar-zoom{display:none;position:fixed;inset:0;z-index:60;"
      "align-items:center;justify-content:center;padding:24px;"
      "background:rgba(0,0,0,0.72);cursor:zoom-out}"
    "#avatar-zoom.on{display:flex}"
    "#avatar-zoom img{max-width:min(90vw,720px);max-height:90vh;"
      "border-radius:12px;background:var(--surface)}"
    /*
     * The `<img>` half of clawt_web_avatar(): decoded and cropped to
     * fill its circle rather than stretched to it, whatever the
     * picture's own aspect ratio was.
     */
    ".web-avatar-img{object-fit:cover}"
    /*
     * Generated faces (0.53.0).  The holder drops the disc's background
     * -- the face is its own shape -- and the SVG fills it.  The eyes
     * move by --look-x/--look-y, which the page-head script sets while
     * the pointer is over the agent; the reach is CLAWT_FACE_LOOK_REACH
     * across and 70% of it down, in the SVG's own units (its viewBox is
     * two wide, and px in an SVG transform is a user unit).  The blink
     * is all CSS: each face's period and offset come from its own
     * --blink-gap and --blink-delay (clawt_face_svg()), so a sidebar
     * never blinks in step, and 2% of a 3.3-5 s period is a 130-200 ms
     * blink.
     */
    ".web-face{background:none!important;overflow:visible}"
    ".web-face svg{width:100%;height:100%;display:block;overflow:visible}"
    ".face .face-eyes{transform:translate(calc(var(--look-x,0)*0.22px),"
      "calc(var(--look-y,0)*0.154px));transition:transform .12s ease-out}"
    ".face .face-eye{transform-box:fill-box;transform-origin:center;"
      "animation:face-blink var(--blink-gap,4000ms) linear "
      "var(--blink-delay,0ms) infinite}"
    "@keyframes face-blink{0%,96%,100%{transform:scaleY(1)}"
      "98%{transform:scaleY(.12)}}"
    "@media (prefers-reduced-motion:reduce){"
      ".face .face-eye{animation:none}"
      ".face .face-eyes{transition:none;transform:none}}"
    /*
     * The face picker: a preview, a grid of shape tiles and a row of
     * colour dots, each a radio inside its label; the radio is hidden
     * and the checked tile gets the ring.
     */
    ".face-picker{border:0;padding:0;margin:0 0 12px;display:flex;"
      "flex-direction:column;align-items:center;gap:8px}"
    ".face-preview{width:96px;height:96px;display:flex;align-items:center;"
      "justify-content:center}"
    ".face-preview svg{width:96px;height:96px}"
    ".face-initials{font-weight:700;font-size:20px;color:var(--ink-2)}"
    ".face-shapes,.face-swatches{display:flex;flex-wrap:wrap;gap:4px;"
      "justify-content:center;max-width:420px}"
    ".face-tile,.face-swatch{position:relative;display:inline-flex;"
      "align-items:center;justify-content:center;border-radius:10px;"
      "padding:4px;border:2px solid transparent;cursor:pointer}"
    ".face-tile{width:44px;height:44px}"
    ".face-tile svg{width:32px;height:32px}"
    ".face-tile input,.face-swatch input{position:absolute;opacity:0;"
      "width:1px;height:1px}"
    ".face-tile:has(input:checked),.face-swatch:has(input:checked){"
      "border-color:var(--info-fg)}"
    ".face-tile:has(input:focus-visible),.face-swatch:has(input:focus-visible)"
      "{outline:2px solid var(--info-fg)}"
    ".dot-swatch{display:block;width:20px;height:20px;border-radius:50%}"
    ".dot-swatch.auto{box-shadow:inset 0 0 0 3px var(--surface),"
      "inset 0 0 0 4px rgba(255,255,255,.8)}"
    /*
     * The derived tones, from the palette rather than computed, so a
     * colour scheme recolours the faces with everything else.
     */
    ".avatar-tone-0{background:var(--info-bg);color:var(--info-fg)}"
    ".avatar-tone-1{background:var(--good-bg);color:var(--good-fg)}"
    ".avatar-tone-2{background:var(--warn-bg);color:var(--warn-fg)}"
    ".avatar-tone-3{background:var(--bad-bg);color:var(--bad-fg)}"
    ".avatar-tone-4{background:var(--neutral-bg);color:var(--neutral-fg)}"
    ".avatar-tone-5{background:var(--surface-2);color:var(--ink-2)}"
    ".avatar-tone-6{background:var(--info-fg);color:var(--surface)}"
    ".avatar-tone-7{background:var(--good-fg);color:var(--surface)}"
    /*
     * Every body in a run indented to the same 36px -- avatar plus its
     * gap -- so the left edge of the text is unbroken down the run.
     */
    /*
     * No white-space:pre-wrap.  A body was plain text with real
     * newlines in it until clawt_markdown_to_html() started rendering
     * it, and pre-wrap over block markup shows every newline between
     * two tags as a blank line -- so the markup's own formatting would
     * become visible gaps down the transcript.  The line breaks
     * somebody typed survive as <br>, which is what the renderer emits
     * for them.
     */
    ".msg-body{word-wrap:break-word;overflow-wrap:anywhere;"
      "margin-left:var(--chat-gutter)}"
    /* a merged delivery's note: one block per result, under the gutter */
    ".merge-sections{margin:6px 0 0 var(--chat-gutter);display:flex;"
      "flex-direction:column;gap:6px}"
    ".merge-section{border:1px solid var(--line);border-radius:8px;"
      "padding:6px 10px;background:var(--surface-2);"
      "overflow-wrap:anywhere}"
    ".merge-section-label{font-size:.85em;font-weight:600;margin-bottom:2px}"
    /* a turn cut short and not resumed: the notice, boxed in warning */
    ".msg-interrupted{border:1px solid var(--warn-fg);border-radius:8px;"
      "padding:6px 10px;background:var(--warn-bg)}"
    /* a rebuild request's loss, above its Approve and Decline */
    ".decision-loses{border:1px solid var(--warn-fg);border-radius:8px;"
      "padding:6px 10px;background:var(--warn-bg);margin:6px 0}"
    ".msg-body code{font-family:var(--mono);font-size:var(--mono-size);"
      "background:var(--surface-2);padding:1px 5px;border-radius:4px}"
    ".msg-body pre{font-family:var(--mono);font-size:var(--mono-size);"
      "background:var(--surface-2);border:1px solid var(--line);"
      "border-radius:var(--radius-sm);padding:12px 14px;overflow-x:auto}"
    /* A code span inside a block is already in the block's box. */
    ".msg-body pre code{background:none;padding:0;font-size:inherit}"
    /*
     * The blocks a rendered message can contain.
     *
     * First and last child lose their outer margin so a one-paragraph
     * message -- which is most of them -- occupies exactly the height
     * of its text and the run spacing stays the measured 30px rather
     * than 30 plus whatever a <p> adds.
     */
    ".msg-body p{margin:0 0 12px}"
    ".msg-body>:first-child{margin-top:0}"
    ".msg-body>:last-child{margin-bottom:0}"
    /*
     * Headings inside a message are the agent's outline, not the
     * page's, so they are sized against the body rather than against
     * the chrome -- an agent that opens with `# Title` should not out-
     * shout the topbar.
     */
    ".msg-body h1,.msg-body h2,.msg-body h3,"
      ".msg-body h4,.msg-body h5,.msg-body h6{"
      "font-weight:700;line-height:1.3;margin:18px 0 8px}"
    ".msg-body h1{font-size:1.25em}"
    ".msg-body h2{font-size:1.15em}"
    ".msg-body h3{font-size:1.05em}"
    ".msg-body h4,.msg-body h5,.msg-body h6{font-size:1em}"
    ".msg-body ul,.msg-body ol{margin:0 0 12px;padding-left:1.4em}"
    ".msg-body li{margin:2px 0}"
    ".msg-body li>ul,.msg-body li>ol{margin-bottom:0}"
    ".msg-body blockquote{margin:0 0 12px;padding-left:12px;"
      "border-left:3px solid var(--line-strong);color:var(--ink-2)}"
    ".msg-body hr{border:0;border-top:1px solid var(--line);margin:18px 0}"
    /*
     * A link an agent wrote is not clickable, in either client.  It is
     * one keystroke between a prompt injection and somewhere else, and
     * a person who can see where it goes is a person who can decide --
     * so the text is marked and the target is printed beside it.
     */
    ".msg-body .md-link{text-decoration:underline;"
      "text-underline-offset:2px}"
    ".msg-body .md-url{color:var(--muted);font-size:0.9em;"
      "word-break:break-all}"
    /*
     * A table scrolls inside its own box rather than widening the
     * message.  The GTK client has to choose between a grid and a
     * record layout because a label cannot scroll; here the column
     * beside it simply does not move.
     */
    ".msg-body .md-table{overflow-x:auto;margin:0 0 12px;"
      "border:1px solid var(--line);border-radius:var(--radius-sm)}"
    ".msg-body table{border-collapse:collapse;width:100%;"
      "font-size:0.95em}"
    /*
     * Every one of these resets something the fleet table's `th` sets.
     *
     * That rule styles a *column heading in the chrome* -- uppercase,
     * letter-spaced, 11px, muted -- and a bare `th` selector reaches
     * into a message as well, so an agent writing `| Team |` got TEAM
     * in the tone the page uses for labels rather than for text.
     * Measured on the rendered page at 4.14:1 against its own
     * background, which is the giveaway: nothing in a message should be
     * quieter than the message.  A table an agent wrote is content, and
     * inherits the body it sits in -- which also carries it into the
     * operator's bubble, where the colour is not the page's at all.
     */
    ".msg-body th,.msg-body td{padding:6px 10px;text-align:left;"
      "border-bottom:1px solid var(--line);vertical-align:top;"
      "color:inherit;font-size:inherit;letter-spacing:normal;"
      "text-transform:none;white-space:normal}"
    ".msg-body thead th{background:var(--surface-2);font-weight:700}"
    ".msg-body tbody tr:last-child td{border-bottom:0}"
    ".msg-body .md-c{text-align:center}"
    ".msg-body .md-r{text-align:right}"
    /*
     * The operator's turns are bubbles, and only the operator's.  An
     * agent's turn runs to dozens of lines with headings and code
     * blocks: a container that long stops reading as a message and
     * starts reading as a panel, and a bubble wide enough to be a bubble
     * is too wide to have a measure.  So the bubble goes where it works,
     * and the asymmetry is what says who is speaking at a glance.
     */
    ".msg-self{display:flex;flex-direction:column;align-items:flex-end}"
    ".msg-self .msg-who{color:var(--muted);font-weight:400;font-size:11px}"
    ".msg-self .msg-body{margin-left:0;max-width:26rem;"
      "background:var(--info-fg);color:var(--surface);"
      "padding:8px 12px;border-radius:12px}"
    /* A run of bubbles reads as one utterance. */
    ".msg-self.run-cont .msg-body{border-top-right-radius:4px}"
    ".msg-self .msg-body code,.msg-self .msg-body pre{"
      "background:rgba(255,255,255,0.18);color:inherit;border-color:"
      "transparent}"
    /*
     * The bubble is painted in the accent, so every token inside it has
     * to come from the bubble rather than from the page -- a muted grey
     * that reads on the canvas is invisible on the accent, and that is
     * the operator's own message.
     */
    ".msg-self .msg-body blockquote{border-left-color:"
      "rgba(255,255,255,0.45);color:inherit}"
    ".msg-self .msg-body hr{border-top-color:rgba(255,255,255,0.35)}"
    ".msg-self .msg-body .md-url{color:inherit;opacity:0.75}"
    ".msg-self .msg-body .md-table,"
      ".msg-self .msg-body th,.msg-self .msg-body td{"
      "border-color:rgba(255,255,255,0.35)}"
    /*
     * No tint on the header row inside a bubble.
     *
     * The tint is what separates a header from its body on the page,
     * and over the accent it lightens the ground under the one row
     * drawn in bold: measured at 3.94:1 against 5.67 for every other
     * line in the same bubble, so the heading was the least readable
     * thing in it.  A firmer rule under the row separates it for
     * nothing, and the bold was already doing most of the work.
     */
    ".msg-self .msg-body thead th{background:none;"
      "border-bottom:2px solid rgba(255,255,255,0.55)}"
    /*
     * A date change is a bigger break than a speaker change, so it gets
     * more room than the gap it sits among.
     */
    ".day-divider{display:flex;align-items:center;gap:12px;"
      "margin:30px 0 4px;font-size:11px;color:var(--muted)}"
    ".day-divider::before,.day-divider::after{content:'';flex:1;height:1px;"
      "background:var(--line)}"
    /*
     * Where a round of a group room starts, drawn like the day's divider
     * one step quieter; and the note under a message whose @mention was
     * kept and not delivered, in the gutter so it reads as about that
     * message rather than as one of its own.
     */
    ".round-divider{display:flex;align-items:center;gap:12px;"
      "margin:18px 0 4px;font-size:11px;color:var(--muted)}"
    ".round-divider::before,.round-divider::after{content:'';flex:1;"
      "height:1px;background:var(--line);opacity:.6}"
    ".skip-note{margin:2px 0 0 var(--chat-gutter);font-size:.85em;"
      "color:var(--muted)}"
    /* What a turn that asked a teammate ended with: there, and quiet. */
    ".msg-interim .msg-body{opacity:.6}"
    /*
     * Fork from here (#152): under the message, out of the way until the
     * message is pointed at or the button has the keyboard -- a button on
     * every line of a long conversation would be most of what it shows.
     */
    ".msg-fork{margin:2px 0 0 var(--chat-gutter);opacity:0;"
      "transition:opacity .1s}"
    ".msg:hover .msg-fork,.msg-fork:focus-within{opacity:1}"
    ".msg-fork button{font-size:.8em;padding:2px 8px}"
    /*
     * Reactions (0.83.0): chips under the message, one per emoji, the
     * operator's own outlined; the picker hides like Fork until pointed at.
     */
    ".msg-reactions{display:flex;flex-wrap:wrap;gap:4px;"
      "margin:4px 0 0 var(--chat-gutter);align-items:center}"
    ".msg-reactions form{display:inline;margin:0}"
    ".react-chip{font-size:.85em;padding:1px 8px;border-radius:999px;"
      "background:var(--neutral-bg);border:1px solid transparent}"
    ".react-chip.mine{border-color:var(--info-fg);background:var(--info-bg)}"
    ".react-picker{display:inline-block;opacity:0;transition:opacity .1s}"
    ".msg:hover .react-picker,.react-picker:focus-within,"
      ".react-picker[open]{opacity:1}"
    ".react-picker summary{cursor:pointer;list-style:none;font-size:.85em;"
      "padding:1px 6px}"
    ".react-picker form{display:flex;gap:2px;flex-wrap:wrap;margin-top:4px}"
    ".react-picker button{font-size:1em;padding:1px 4px}"
    ".react-picker input{width:9em;font-size:.85em}"
    ".session-delete>summary{list-style:none;display:inline-block}"
    ".session-delete>summary::-webkit-details-marker{display:none}"
    ".session-lineage{display:block;font-size:.75em;opacity:.75}"
    /*
     * A cross-talk summary: the daemon's note about a conversation
     * between agents, boxed in the info tone, with its Flow links under.
     */
    ".msg-crosstalk .msg-body{border:1px solid var(--info-fg);"
      "border-radius:8px;padding:6px 10px;background:var(--info-bg)}"
    ".crosstalk-actions{margin:4px 0 0 var(--chat-gutter);display:flex;"
      "flex-wrap:wrap;gap:12px;font-size:.85em}"
    /*
     * Another agent's long request, folded to one line: a summary that
     * reads as a quiet card under the gutter, its marker drawn by us so
     * it is the same triangle in every browser.  Opened, the body is the
     * ordinary message body inside it, and the actions sit under it.
     */
    ".fold{margin:0}"
    ".fold>summary{list-style:none;cursor:pointer;display:flex;gap:7px;"
      "align-items:center;margin-left:var(--chat-gutter);padding:6px 12px;"
      "border-radius:var(--radius);background:var(--surface-2);"
      "color:var(--muted);max-width:100%;box-sizing:border-box}"
    ".fold>summary::-webkit-details-marker{display:none}"
    ".fold>summary::before{content:'\\25B8';flex:none}"
    ".fold[open]>summary::before{content:'\\25BE'}"
    ".fold>summary:hover{color:var(--ink)}"
    ".fold>summary:focus-visible{outline:2px solid var(--info-fg)}"
    ".fold-preview{overflow:hidden;text-overflow:ellipsis;"
      "white-space:nowrap;min-width:0}"
    ".fold[open]>summary .fold-preview{opacity:.7}"
    ".fold>.msg-body{margin-top:6px}"
    ".fold-actions{display:flex;gap:14px;margin:4px 0 0 var(--chat-gutter);"
      "font-size:.85em}"
    ".fold-actions button,.fold-actions a{background:none;border:0;"
      "padding:0;font:inherit;color:var(--muted);cursor:pointer;"
      "text-decoration:none}"
    ".fold-actions button:hover,.fold-actions a:hover{color:var(--ink)}"
    /*
     * The exchange beside the chat: fixed to the right edge, the whole
     * height, gone while it is empty -- which is how Close and Escape
     * hide it, by emptying it.  On a phone it is the whole width.
     */
    ".exchange-panel{position:fixed;top:0;right:0;bottom:0;z-index:40;"
      "width:min(440px,100vw);box-sizing:border-box;overflow-y:auto;"
      "background:var(--surface);border-left:1px solid var(--line-strong);"
      "box-shadow:-8px 0 24px rgba(0,0,0,.12);padding:14px 16px}"
    ".exchange-panel:empty{display:none}"
    ".exchange-head{display:flex;align-items:baseline;gap:12px;"
      "justify-content:space-between;margin-bottom:10px}"
    ".exchange-list{list-style:none;margin:0;padding:0;display:flex;"
      "flex-direction:column;gap:12px}"
    ".exchange-who{font-size:.8em;color:var(--muted);margin-bottom:3px}"
    ".exchange-list .msg-body{margin-left:0}"
    ".exchange-request .msg-body{background:var(--surface-2);"
      "border-radius:var(--radius);padding:8px 12px}"
    /*
     * The gutter stops being affordable on a narrow screen: at 360px the
     * indent takes the measure below the comfortable range, and the
     * avatar is the first thing that should go rather than the text.
     */
    "@media (max-width:26rem){.msg-body{margin-left:0}"
      ".msg-avatar{display:none}}"

    /*
     * The rule drawn where reading left off, and the pill that offers to
     * go there. The GTK client grew both together in one state; here the
     * state is the browser's scroll position, so the two are driven by
     * the script in the page head rather than by the server -- but they
     * are the same pair, and appear only when something has actually
     * arrived rather than merely because the reader scrolled up.
     */
    /*
     * The unread pill -- what has arrived from an agent since its
     * conversation was last opened.  Filled, because every other badge
     * in that row is outlined: filled means for you, outlined means
     * about the agent.  Tokens, never a hex value, so a palette
     * recolours it for free.
     */
    ".unread-badge{display:inline-block;min-width:8px;padding:1px 6px;"
    "border-radius:9px;font-size:11px;font-weight:700;line-height:16px;"
    "text-align:center;background:var(--info-fg);color:var(--surface);"
    "margin-left:6px;}"
    /* Colour is never the only signal; the name goes bold beside it. */
    ".agent-row.is-unread .agent-name{font-weight:700;}"
    /*
     * A muted agent's pill: still there, so something is seen to be
     * waiting, but faded -- it is in no total and asks for nothing.
     */
    ".unread-badge.is-muted{opacity:.45;}"
    /*
     * The Notifications page: a heading per section, and rows drawn as
     * the alert rows were, each with its right-click menu after it.
     */
    ".notice-section{margin:18px 0 6px;font-size:14px;}"
    "a.notice-row{display:block;color:inherit;text-decoration:none;}"
    ".notices .row-menu{margin:0 0 8px;}"
    /*
     * An agent row's menu, drawn after the row and opened by a
     * right-click (the page script).  The summary is there for the
     * keyboard and kept small; the items appear only while it is open.
     */
    ".row-menu{margin:0 20px 4px;font-size:12px}"
    ".row-menu>summary{cursor:pointer;color:var(--muted);"
      "opacity:0.6;list-style:none;font-size:11px;padding:0 4px}"
    ".row-menu>summary::-webkit-details-marker{display:none}"
    ".row-menu:not([open])>summary{position:absolute;width:1px;height:1px;"
      "overflow:hidden;clip:rect(0 0 0 0)}"
    ".row-menu[open]{padding:6px;border:1px solid var(--line);"
      "border-radius:8px;background:var(--surface)}"
    ".row-menu-items{display:flex;flex-direction:column;gap:4px}"
    ".mark-all-read{margin:4px 20px 8px;font-size:12px}"
    ".unread-rule{display:flex;align-items:center;gap:12px;margin:26px 0 22px;"
      "font-size:11px;letter-spacing:0.08em;text-transform:uppercase;"
      "color:var(--bad-fg)}"
    ".unread-rule::before,.unread-rule::after{content:'';flex:1;height:1px;"
      "background:var(--bad-fg);opacity:0.45}"
    ".jump-pill{position:absolute;left:50%;transform:translateX(-50%);"
      "bottom:12px;z-index:5;display:none;align-items:center;gap:7px;"
      "padding:7px 15px;border-radius:9999px;border:1px solid var(--line);"
      "background:var(--surface);color:var(--ink);cursor:pointer;"
      "font-family:var(--sans);font-size:12px;"
      "box-shadow:0 2px 8px rgba(0,0,0,0.10)}"
    ".jump-pill.on{display:inline-flex}"
    ".jump-pill:hover{border-color:var(--line-strong)}"
    /* The transcript is the pill's containing block, so it floats over
     * the messages rather than over the whole frame. */
    ".chat-body{position:relative;display:flex;flex-direction:column;"
      "flex:1;min-height:0}"
    ".composer{border-top:1px solid var(--line);background:var(--surface);"
      "position:relative;padding:16px 32px}"
    /*
     * The reserved scrollbar gutter is on the form, not on the
     * composer.
     *
     * It has to be somewhere: the transcript above is the scroller and
     * reserves one, so a composer that did not would put the entry 15px
     * wider than the text over it -- close enough to look like a
     * rendering fault rather than a difference.  But `scrollbar-gutter`
     * only applies to a scroll container, and a scroll container clips:
     * on the composer it clipped the completion lists, which sit above
     * the entry and therefore outside it.  Both were affected, and the
     * slash list had been clipped since it was written -- visible as a
     * sliver at the left, which reads as a stylesheet bug rather than
     * as an element that is 122px tall inside a 74px box.
     *
     * On the form the reservation still reaches `.composer-inner`, so
     * the column lines up exactly as before, and the lists hang off
     * `.composer` instead, which no longer clips anything.
     */
    ".composer-form{overflow:hidden;scrollbar-gutter:stable}"
    /*
     * The completion lists, in the entry's column rather than the
     * composer's full width.  Same two variables `.composer-inner`
     * uses, so the two cannot drift apart; the padding is the
     * composer's own, which the absolute positioning would otherwise
     * escape.
     */
    ".composer-pop{position:absolute;left:0;right:0;bottom:100%;"
      "padding:0 32px}"
    ".composer-pop-inner{max-width:var(--chat-measure);margin:0 auto;"
      "padding-left:var(--chat-gutter);position:relative}"
    /*
     * The composer follows the transcript's column.  A full-width entry
     * under a narrow column of text reads as a rendering fault rather
     * than as a layout: the thing you read and the thing you type into
     * should be the same column.
     *
     * The column, though -- not the clamp.  Both are 40rem and centred
     * alike, and they still did not line up, because only the
     * transcript spends anything on the avatar: a body starts a gutter
     * in and the entry started at the clamp, so the strongest vertical
     * line on the page stood inside the column kept empty for faces.
     * box-sizing is border-box throughout, so the padding takes the
     * indent out of the 40rem rather than adding to it and the trailing
     * edges stay together.
     */
    ".composer-inner{max-width:var(--chat-measure);margin:0 auto;display:flex;gap:10px;"
      "align-items:flex-end;padding-left:var(--chat-gutter);"
      "position:relative}"
    /*
     * Narrow enough and the avatar is hidden, so there is no gutter to
     * stand past and the composer goes back to the clamp with the
     * bodies.  It has to sit *after* the rule above: the selectors are
     * identical in specificity, so source order is the only thing
     * deciding, and grouped with the other narrow overrides -- which
     * appear earlier in this sheet -- it would lose every time and do
     * nothing at all.
     */
    "@media (max-width:26rem){.composer-inner{padding-left:0}}"
    /*
     * The `/` completions.
     *
     * Positioned against the composer row rather than the page, so it
     * opens over the transcript directly above the box being typed in.
     * `display:none` until the script adds `.on`: an empty popover
     * drawn under every composer would take a row of height from the
     * conversation for something nobody has asked for.
     */
    ".slash-popover{display:none;z-index:6;"
      "max-height:16rem;overflow-y:auto;margin-bottom:6px;"
      "border:1px solid var(--line);border-radius:8px;"
      "background:var(--surface);box-shadow:0 2px 12px rgba(0,0,0,0.14)}"
    ".slash-popover.on{display:block}"
    ".slash-item{display:flex;gap:10px;align-items:baseline;width:100%;"
      "padding:7px 12px;border:0;background:none;color:var(--ink);"
      "font-family:var(--sans);font-size:13px;text-align:left;"
      "cursor:pointer}"
    ".slash-item:hover{background:var(--canvas)}"
    /*
     * The keyboard-highlighted row.  Not the same as :hover, which
     * follows the pointer and would fight with it: arrowing down a list
     * while the pointer happens to rest over row three has to leave no
     * doubt which one Return takes.
     */
    ".slash-item.completion-active{background:var(--canvas);"
      "box-shadow:inset 2px 0 0 var(--info-fg)}"
    ".slash-name{font-family:var(--mono);color:var(--info-fg);"
      "white-space:nowrap}"
    ".slash-hint{color:var(--muted);font-size:12px;overflow:hidden;"
      "text-overflow:ellipsis;white-space:nowrap}"
    ".composer textarea{flex:1;min-height:2.6rem;max-height:14rem;"
      "font-family:var(--sans);font-size:14px}"
    /*
     * Stop does not wrap or shrink.  It appears mid-conversation, and a
     * button that reflows the row as it arrives moves Send under a
     * cursor that was aiming at it.
     */
    ".composer-inner .stop-turn{white-space:nowrap;flex:none}"
    /*
     * Attach sits beside Send at its height and never wraps, for the
     * reason Stop does not; the chips above the row are the files that
     * will go, each with its own x.
     */
    ".composer-inner .attach-pick{white-space:nowrap;flex:none;"
      "cursor:pointer;align-self:stretch;display:flex;align-items:center}"
    ".file-chips{max-width:var(--chat-measure);margin:0 auto;display:flex;"
      "flex-wrap:wrap;gap:6px}"
    ".file-chips:not(:empty){padding:8px 0 0}"
    ".file-chip{display:inline-flex;align-items:center;gap:4px;"
      "padding:2px 4px 2px 10px;border:1px solid var(--line);"
      "border-radius:999px;background:var(--canvas);font-size:12px;"
      "max-width:16rem;overflow:hidden;text-overflow:ellipsis;"
      "white-space:nowrap}"
    ".file-chip-drop{border:0;background:none;color:var(--muted);"
      "cursor:pointer;font-size:14px;line-height:1;padding:0 4px}"
    ".file-chip-drop:hover{color:var(--ink)}"
    /*
     * A conversation's Files page: tiles that wrap, each a fixed-height
     * preview over a name and a line of who and when.  The preview box
     * is the same for every kind so a grid of mixed files lines up.
     */
    ".file-grid{display:grid;gap:14px;"
      "grid-template-columns:repeat(auto-fill,minmax(min(11rem,100%),1fr))}"
    ".file-tile{display:flex;flex-direction:column;border:1px solid var(--line);"
      "border-radius:8px;background:var(--surface);overflow:hidden;min-width:0}"
    ".file-tile.file-gone{opacity:0.6}"
    ".file-tile-thumb,.file-tile-text,.file-tile-label{height:9rem;width:100%;"
      "margin:0;background:var(--canvas);box-sizing:border-box}"
    ".file-tile-thumb{object-fit:contain;display:block}"
    ".file-tile-text{padding:8px;font-family:var(--mono);font-size:11px;"
      "overflow:hidden;white-space:pre;color:var(--ink)}"
    ".file-tile-label{display:flex;align-items:center;justify-content:center;"
      "color:var(--muted);font-size:13px;text-transform:uppercase}"
    ".file-tile-caption{display:flex;flex-direction:column;gap:2px;"
      "padding:8px 10px;min-width:0}"
    ".file-tile-name{font-size:13px;overflow:hidden;text-overflow:ellipsis;"
      "white-space:nowrap}"
    ".file-tile-meta{font-size:11px;color:var(--muted);overflow:hidden;"
      "text-overflow:ellipsis;white-space:nowrap}"

    /* ── Console ── */
    ".console{font-family:var(--mono);font-size:var(--mono-size);white-space:pre-wrap;"
      "background:var(--surface-2);border:1px solid var(--line);"
      "border-radius:var(--radius-sm);padding:14px 16px;overflow-x:auto;"
      "max-height:26rem;overflow-y:auto;margin:0}"
    ".mono{font-family:var(--mono);font-size:var(--mono-size)}"
    /*
     * A pairing code is read off one screen and typed into another, so it
     * is drawn as large as a heading and spaced so "123 456" cannot be
     * misread as one run of digits.  After a mono rule, which it beats.
     */
    ".pair-code.mono{font-size:2rem;font-weight:600;letter-spacing:.15em;"
      "margin:4px 0 8px}"
    ".pair-code.expired{opacity:.45;text-decoration:line-through}"
    /*
     * The pairing QR code at a fixed size: the SVG carries no width of its
     * own, and a code stretched to a wide card is too large for a phone
     * held at a normal distance to frame.  Its white is its own, not the
     * theme's, because an inverted code is one many scanners refuse.
     */
    ".pair-qr{width:240px;max-width:100%;margin:4px 0 8px;line-height:0}"
    ".pair-qr svg{width:100%;height:auto;display:block;border-radius:4px}"
    ".pair-link{word-break:break-all;font-family:var(--mono);"
      "font-size:var(--mono-size);color:var(--muted);user-select:all}"
    "kbd{font-family:var(--mono);font-size:11.5px;border:1px solid var(--line);"
      "border-radius:4px;background:var(--surface-2);padding:1px 5px}"

    /* ── Tables ── */
    ".table-wrap{overflow-x:auto;border:1px solid var(--line);"
      "border-radius:var(--radius);background:var(--surface)}"
    "table{border-collapse:collapse;width:100%;font-size:13px}"
    "th{text-align:left;font-size:11px;letter-spacing:0.06em;"
      "text-transform:uppercase;color:var(--muted);font-weight:600;"
      "padding:12px 16px;border-bottom:1px solid var(--line);white-space:nowrap}"
    "td{padding:11px 16px;border-bottom:1px solid var(--line)}"
    "tr:last-child td{border-bottom:0}"
    "td.num{font-family:var(--mono);text-align:right;white-space:nowrap}"
    "tfoot td{font-weight:600;border-top:1px solid var(--line-strong)}"

    /* ── Notices ── */
    ".notice{border:1px solid var(--line);border-left:3px solid var(--warn-fg);"
      "background:var(--warn-bg);color:var(--warn-fg);padding:12px 16px;"
      "border-radius:var(--radius-sm);margin-bottom:16px;font-size:13px}"
    /* A Grok bot's report or routine prompt: kept as written, wrapped. */
    ".grok-report{font-family:var(--mono);font-size:var(--mono-size);"
    "white-space:pre-wrap;overflow-wrap:anywhere;max-height:24rem;"
    "overflow:auto;border:1px solid var(--line);border-radius:6px;"
    "padding:8px 10px;margin:6px 0 0}"
    ".proposal-text{font-family:var(--mono);font-size:var(--mono-size);"
    "white-space:pre-wrap;overflow-wrap:anywhere;max-height:32rem;"
    "overflow:auto;border:1px solid var(--line);border-radius:6px;"
    "padding:8px 10px;margin:6px 0}"
    ".notice-bad{border-left-color:var(--bad-fg);background:var(--bad-bg);"
      "color:var(--bad-fg)}"
    ".notice-info{border-left-color:var(--info-fg);background:var(--info-bg);"
      "color:var(--info-fg)}"
    /* The Why? view (VENTURE #149): a diff whose lines are links. */
    ".diff-why a.diff-line{color:inherit;text-decoration:none;display:block}"
    ".diff-why a.diff-line:hover{background:var(--surface-2,var(--line))}"
    ".diff-why span{display:block}"
    ".why-answer{border:1px solid var(--line);border-radius:6px;"
      "padding:10px 12px;margin:8px 0}"
    ".why-commit{font-family:var(--mono);font-weight:600;margin-bottom:6px}"
    ".why-hop{display:flex;gap:10px;align-items:baseline;flex-wrap:wrap;"
      "padding:3px 0}"
    ".why-label{min-width:5.5rem;color:var(--muted,inherit);font-size:13px}"
    ".why-text{white-space:pre-wrap;flex:1}"
    /*
     * Rehearsals (VENTURE #148): a held call -- stubbed or contained, the
     * ones that would have left the fleet -- stands out from the reads
     * around it, and the report open under the list is marked in it.
     */
    ".rehearsal-held td{background:var(--warn-bg);color:var(--warn-fg)}"
    ".rehearsal-held td:first-child{box-shadow:inset 3px 0 0 var(--warn-fg);"
      "font-weight:600}"
    ".rehearsal-calls td{vertical-align:top}"
    ".rehearsal-calls pre{margin:0;max-height:16rem;overflow:auto}"
    ".rehearsal-selected td{background:var(--surface-2,var(--line))}"
    ".rehearsal-action{display:inline;margin:0}"
    "#rehearsal-detail details{margin:4px 0}"
    "#rehearsal-detail summary{cursor:pointer;font-family:var(--mono);"
      "font-size:var(--mono-size)}"
    ".toast{position:fixed;right:20px;bottom:20px;z-index:50;"
      "background:var(--ink);color:var(--canvas);padding:11px 16px;"
      "border-radius:var(--radius-sm);font-size:13px;max-width:24rem;"
      "white-space:pre-line;"
      "animation:rise 300ms cubic-bezier(.16,1,.3,1)}"

    /* ── Detail/summary ── */
    "details{border:1px solid var(--line);border-radius:var(--radius);"
      "background:var(--surface);margin-bottom:12px}"
    "summary{padding:13px 18px;cursor:pointer;font-weight:500;"
      "list-style:none;display:flex;align-items:center;gap:10px}"
    "summary::-webkit-details-marker{display:none}"
    "summary::before{content:\"+\";font-family:var(--mono);color:var(--muted);"
      "width:1em}"
    "details[open]>summary::before{content:\"\\2212\"}"
    "details>.details-body{padding:0 18px 18px}"

    "a{color:var(--ink)}"
    ".muted{color:var(--muted)}"
    ".small{font-size:12.5px}"

    /*
     * The persona-size note.  A badge on its own line above the sentence,
     * because the sentence names the files to shorten and wrapping it
     * around a floated badge would break exactly where somebody reads.
     */
    ".clawt-identity-size{margin-top:.5rem;display:flex;flex-direction:column;"
      "align-items:flex-start;gap:.25rem}"
    ".clawt-identity-size p{margin:0}"

    /*
     * The connection banner.  Full width of the content column and above
     * the page rather than floating over it: it describes a state the
     * whole page is in, and a reader scrolling away from it would be
     * scrolling away from the reason nothing is updating.
     */
    ".clawt-connection-banner{background:var(--warn-bg);color:var(--warn-fg);"
      "border-bottom:1px solid var(--line);padding:.6rem 1rem;"
      "font-size:13px}"
    ".clawt-connection-banner p{margin:0}"
    ".stack>*+*{margin-top:12px}"
    ".htmx-request .htmx-hide{opacity:.5}"

    /* ── The drawn office (web-office-view.c, data/web/office.js) ── */
    /*
     * Two canvases stacked in one stage: the floor, which leans back
     * under a CSS transform when tilted, and the people over it.  The
     * stage clips, because a tilted floor's near edge is wider than the
     * flat one.  The light sits between them: the hour tints the floor
     * and the vignette darkens its edges, and neither dims a face or a
     * nameplate.
     */
    ".office-view{margin:0 0 28px}"
    ".office-bar{display:flex;align-items:center;gap:10px;flex-wrap:wrap;"
      "margin:0 0 10px}"
    ".office-world-name{font-weight:700;font-size:1.05rem;margin-right:auto}"
    ".office-toggle[aria-pressed=\"true\"]{background:var(--ink);color:var(--canvas);"
      "border-color:var(--ink)}"
    ".office-stage{position:relative;overflow:hidden;border-radius:var(--radius);"
      "border:1px solid var(--line);background:radial-gradient(ellipse at 50% 30%,"
      "var(--surface-2),var(--canvas));min-height:240px}"
    ".office-floor{position:absolute;top:0;image-rendering:pixelated;"
      "transform-origin:50% 50%;box-shadow:0 30px 60px -30px rgba(0,0,0,.45)}"
    ".office-actors{position:absolute;inset:0 auto auto 0}"
    ".office-light{position:absolute;inset:0;pointer-events:none;"
      "background:radial-gradient(ellipse at 50% 45%,transparent 55%,"
      "rgba(0,0,0,.28) 100%),linear-gradient(var(--office-tint,transparent),"
      "var(--office-tint,transparent))}"
    ".office-tip{position:absolute;z-index:2;max-width:18rem;pointer-events:none;"
      "background:var(--surface);color:var(--ink);border:1px solid var(--line-strong);"
      "border-radius:var(--radius-sm);padding:6px 9px;font-size:12px;"
      "box-shadow:0 6px 18px rgba(0,0,0,.18);display:flex;flex-direction:column;gap:2px}"
    ".office-tip[hidden],.office-sim[hidden]{display:none}"
    ".office-tip em{font-style:normal;color:var(--muted)}"
    ".office-tip small{color:var(--info-fg)}"
    ".office-simulated .office-stage{outline:2px dashed var(--warn-fg);outline-offset:3px}"
    /*
     * The usage details panel: dark in either theme, like the board on
     * the wall it opens from, so the tones are the board's bright ones.
     * Never wider or taller than the stage; past that it scrolls, and a
     * cell too narrow for its words ends them with an ellipsis.
     */
    ".office-usage-panel{position:absolute;z-index:3;background:#12141a;"
      "color:#fff;border:1px solid #464c5c;border-radius:var(--radius-sm);"
      "padding:8px 10px;font-size:12px;line-height:1.5;overflow:auto;"
      "box-shadow:0 8px 24px rgba(0,0,0,.35)}"
    ".office-usage-panel[hidden]{display:none}"
    ".office-usage-panel h3{margin:0 0 4px;font-size:12px;font-weight:700}"
    ".office-usage-panel table{border-collapse:collapse}"
    ".office-usage-panel th{text-align:left;font-weight:700;padding:6px 0 0}"
    ".office-usage-panel td{padding:0 8px 0 0;white-space:nowrap;overflow:hidden;"
      "text-overflow:ellipsis;max-width:14rem;color:#bec3d2}"
    ".office-usage-panel td.value{color:#fff}"
    ".office-usage-panel .status td,.office-usage-panel td.reset{color:#969cac}"
    ".office-usage-panel .bar{display:inline-block;width:60px;height:6px;background:#3c404c;"
      "vertical-align:middle}"
    ".office-usage-panel .bar span{display:block;height:100%}"

    /* ── The drawer's memory ── */
    /*
     * The checkbox is never seen; it is the drawer's memory.
     *
     * It has to live outside the sidebar because the sidebar is swapped
     * outerHTML on every `sse:fleet` event -- a <details> or any state
     * held inside it would close itself whenever an agent changed state,
     * which on a live fleet is constantly.  A hidden input before it in
     * the same grid, driven by a <label for>, survives every swap.
     *
     * display:none rather than a visually-hidden position:absolute: a
     * label still toggles a display:none checkbox, and this way it takes
     * no grid track.
     */
    ".nav-toggle{display:none}"
    ".nav-button{display:none}"

    /* ── Narrow ── */
    "@media (max-width:56rem){"
      /*
       * Two rows, and both children are placed explicitly.
       *
       * Left to implicit placement the content lands in whichever track
       * comes first, and with the sidebar display:none there is only one
       * item -- so it took the `auto` track and sized to its own
       * content.  Measured on a 375x812 phone: an 812px app box with the
       * composer ending at y=492 and 320px of blank screen below it.
       * A row count cannot describe a layout whose item count changes.
       *
       * minmax(0,1fr) rather than 1fr, because 1fr's minimum is
       * min-content: a long transcript would push the track past the
       * viewport instead of scrolling inside it.
       */
      ".app{grid-template-columns:1fr;grid-template-rows:auto minmax(0,1fr)}"
      /* The handle is a desktop column. The drawer does not grow one. */
      ".sidebar-resize{display:none}"
      /*
       * Closed by default, rather than a 14rem band above every page.
       * On a ~660px phone viewport that band was a third of the screen
       * permanently spent on navigation, and the content began below it
       * on every view.
       */
      ".sidebar{display:none;border-right:0;grid-row:1;grid-column:1;"
        "border-bottom:1px solid var(--line)}"
      ".content{grid-row:2;grid-column:1;min-height:0}"
      /* Keep the real checkbox keyboard-operable without JavaScript.
       * Absolute positioning keeps it out of the two-track grid. */
      ".nav-toggle{display:block;position:absolute;width:1px;height:1px;"
        "padding:0;border:0;overflow:hidden;clip-path:inset(50%)}"
      ".nav-toggle:focus-visible~.content .nav-button{"
        "outline:2px solid var(--info-fg);outline-offset:3px}"
      ".nav-toggle:checked~.sidebar{display:flex;max-height:60vh;"
        "max-height:60dvh}"
      ".nav-button{display:inline-flex;align-items:center;"
        "justify-content:center;width:2.25rem;height:2.25rem;margin-right:2px;"
        "border:1px solid var(--line-strong);border-radius:var(--radius-sm);"
        "background:var(--surface);color:var(--ink);cursor:pointer;"
        "font-size:15px;line-height:1;flex:none}"
      ".view-pad,.view-wide{padding:20px 18px 40px}"
      ".transcript,.composer{padding-left:18px;padding-right:18px}"
    "}"
    "@media (prefers-reduced-motion:reduce){"
      "*{animation:none!important;transition:none!important}"
    "}";
}
