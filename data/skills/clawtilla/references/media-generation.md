# Media generation: Meshy and PixelLab

Paid services an agent (or the office) can make art with. Source doc: docs/media-generation.org. Code: src/integration/clawt-media.c (requests, prices, file names, spend), src/core/daemon-media.c (keys, jobs, files), ai-glib's `AiMeshyClient` / `AiPixellabClient`.

| Service | Makes | Priced |
|---|---|---|
| Meshy (API v2, ai-glib 0.25) | models: `text-to-3d` (one task, mesh + texture; `should_texture: false` for the mesh alone), `image-to-3d`, `multi-image-to-3d`, `retexture`, `remesh`, `convert`, `resize`, `uv-unwrap`, `model-edit`; characters: `rig` (with walking and running clips), `rig-check` (an answer, not a file), `animate`, `text-to-motion`, `video-to-motion`; pictures: `text-to-image`, `image-to-image`, `relief`; 3D printing: `print-analyze` (free, an answer), `print-repair`, `print-split`, `print-multi-color` | credits, from Meshy's price list |
| PixelLab | pictures: `image` (16-400 px; `model: pixen`), `bitforge`, `rotate`, `inpaint`, `remove-background`; characters: `character-v3` (prefer it to `character-8`), `character-4`, `character-8`, `character-animate`; `animate-v3` (any frame up to 256x256; prefer it to `animate`, 64x64); objects: `object-1`, `object-8`, `object-animate`, `object-state`, `object-expand`, `object-select`, `object-dismiss`; maps: `tileset-topdown`, `tileset-sidescroller`, `isometric-tile`, `map-object`; music: `music` (two takes, MP3: `music`, `music:1`), `music-loop` (`song_id` from the music job's output), `music-style`, `music-lyrics` (text for `music`); **sound effects are separate**: `sound-effect` (one short WAV clip, `sound`) | dollars, decided by PixelLab after the call |

Meshy v2 defaults: `image-to-3d`, `multi-image-to-3d` and `retexture` return **only a GLB** unless `target_formats` lists more; `remesh` no longer resizes or converts (ai-glib refuses `resize_height`, `origin_at`, `auto_size`... on it: run `resize`/`convert` on its task); `rig` uses the `mixamo` skeleton unless `skeleton_template: meshyrig` (the office asks for `meshyrig` at 1.7 m). Meshy v2 refuses an unknown field with a 400.

## Give an agent one

```yaml
integrations:
  - name: meshy
    type: meshy            # or pixellab
    scope: selected
    agents: [artist]
    token: {file: ~/.clawtilla/secrets/meshy.key}
```

`one_per_agent`; the only required key is `token` (a secret reference); `url` only for a proxy/test server (https or loopback). Then **restart the agent** -- the tool list is read at session start. `clawtilla integration health AGENT NAME` checks on paper and never calls the service; the agent's `_balance` tool tries the key.

## Tools (all gated on the binding; offered only to agents in scope)

`clawtilla_meshy_generate` / `clawtilla_pixellab_generate` (external, **asked by default**), `clawtilla_meshy_job` / `clawtilla_pixellab_job` (read), `clawtilla_meshy_cancel` (external), `clawtilla_meshy_balance` / `clawtilla_pixellab_balance` (read). Arguments and gates are in [mcp-tools-2.md](mcp-tools-2.md).

- `params` is the service's own fields, passed untouched; `images` maps a field to a path (`{"image_url": "ref.png"}`), or to a **list** of paths for a field that takes several (`image_urls`, `reference_image_urls`, `style_images`), each read **only** from the agent's workspace (relative paths) or the exchange, canonicalised; one refused path refuses the call.
- `prompt` on Meshy `retexture` is sent as `texture_prompt` (v2 has no `prompt` there); a `texture_prompt` in `params` wins.
- A generate answers with a job id; a PixelLab picture is saved at once. Check the rest with the `_job` tool, which saves every named result the first time it sees the job done.
- A finished job's reply names the id a next step needs: Meshy's task id (`input_task_id` to rig/remesh/retexture/convert/resize, `rig_task_id` to animate), PixelLab's character id (`character_id`) and object id (`object_id`). Always ask by the id the generate call gave; jobs saved before the v2 move (`text-to-3d:<preview>:<refine>`) still resume.
- **Answers that are not files** (print-analyze's verdict, rig-check's reasons, object-select's `created_object_ids`, a song's ids and loop points) are shown in the `_job` reply (cut at 4000 bytes) and saved whole as `output.json`. A job with no files and no answer (object-dismiss) is done, not an error.
- **Reviews**: an object job can finish with PixelLab status `review` (`object-1`: `candidate-N` files, not objects yet) or `review-expansion` (`object-expand`: proposed directions). The reply says so and how to choose: `object-select` with `params: {"object_id", "indices"}` keeps candidates (no `indices` keeps an expansion), `object-dismiss` deletes them.
- Jobs are per agent (`<state_dir>/media/jobs.json`): another agent's id is "not one you started".

## Approvals: the one tool family that asks by default, by what the operation does

One table decides, `clawt_media_operation_effect()` (src/integration/clawt-media.c); anything it does not name is paid:

| Effect | Operations | With no matching rule |
|---|---|---|
| paid | everything not below | a policy ask with the price first ("Meshy rig: about 5 credits"; PixelLab: "priced by PixelLab when it is done, most calls cost $0.01 to $0.08") |
| free | Meshy `print-analyze` (0 credits, changes nothing) | runs, no card |
| destructive | PixelLab `object-dismiss` (deletes every candidate) | a plain confirmation card saying what it deletes, **no cost line** |

`rig-check`, `convert`, `resize` (1 credit) and `object-select` are paid. A policy rule is read first for every effect (`ask` can still ask about a free one). To trust an agent: `policy.rules: ["clawtilla_pixellab_*=allow"]`. A `deny` rule turns a service off for one agent without unbinding it. Rules are read before the default. The call is **held** until the operator answers (up to `policy.ask_timeout_seconds`, default 600), and every paid tool's description tells the agent to keep waiting: an agent that ends its turn on a held call withdraws the ask, so the operator's approval then finds nothing (a Codex agent did, after four minutes of re-checking).

## Results

- Saved to `<exchange>/<agent>/media/<job>/` (in a computer `/mnt/clawtilla/exchange/<agent>/media/<job>/`), else `<workspace>/media/<job>/`, with `provenance.yaml` (service, operation, prompt, job, cost, terms).
- https only, no credential, capped while read: 48 MiB pictures/sheets/sounds, 200 MiB models/motions. A non-https link is listed "not saved".
- Exception: a PixelLab **object's** sprite sheet (`<base-url>/objects/<id>/spritesheet`) needs the token: the daemon sends its own key for the service as `Authorization: Bearer` on that path only, refuses a redirect, never logs it, and still caps the reply while reading. A non-2xx reply is "not saved", never saved as the file.
- File extensions follow a `data:` result's media type: `text/plain` -> `.txt` (music-style, music-lyrics), `audio/mpeg` -> `.mp3`, unknown -> `.bin`.
- **Meshy deletes results after about three days** -- collect them with the `_job` tool in time.

## Spend

- Recorded per agent in `<state_dir>/stores/<id>/media-spend.ndjson` when saved; the **daily caps count it** (`daily_agent_budget_micros`, `daily_fleet_budget_micros`).
- Meshy credits count only with `orchestration.meshy_credit_micros` set (micro-dollars per credit); otherwise they are shown as credits and are in no dollar figure -- unknown, not free.
- Spending pages and `clawtilla cost` add "Paid media: $X over N calls, on top of the total" under the table.

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| tool not offered | agent not in the integration's scope, or not restarted since |
| "a paid service: each call is asked..." (or "it deletes something...") on the link route | that route cannot wait; the `.mcp.json` server asks instead |
| "waiting for a choice (review)" | choose with `object-select` (indices) or `object-dismiss` |
| `402` | out of credits / Meshy free plan |
| `429` with a delay / naming concurrency | rate limit / plan's concurrent-job cap |
| "outside your workspace and the exchange" | copy the picture into the workspace or exchange |
| files gone after days | Meshy's retention; run the job again |
