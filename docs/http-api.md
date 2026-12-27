# HTTP API reference

All routes use the configured server host and port (default `http://127.0.0.1:8122`). The server speaks HTTP through Qt 6 QHttpServer. For external access place it behind a trusted TLS reverse proxy rather than exposing the backend listener directly.

**Security (temporary development mode):** the MAP HTTP API does not authenticate
incoming requests. GET, PUT and DELETE—including destructive cache/source deletion,
provider administration and upstream cancellation—are reachable by any client
with network access to the server. Limit the listener to trusted clients with
loopback/private binding, firewall rules or an authenticated reverse proxy.
CORS alone does not provide access control. The previous inbound read/delete
API keys and their CLI/configuration options have been removed. Outgoing keys
for older/third-party upstreams are a separate configuration feature.

Except where noted, successful GETs use HTTP `200`. `OPTIONS` is supported for the registered routes. A full request/admission queue returns HTTP `503`; terrain admission paths may include `Retry-After: 1`.

## Endpoints

| Method | Route | Result |
| --- | --- | --- |
| GET | `/status` | Plain-text Qt/server and terrain status |
| GET | `/map/v1/providers` | Local editable raster-provider catalog |
| GET | `/map/v1/providers/available` | Local + inherited providers, read-only |
| PUT | `/map/v1/providers` | Replace and persist local provider catalog (unauthenticated) |
| PUT | `/map/v1/providers/inherited` | Locally enable/disable one inherited provider (unauthenticated) |
| PUT | `/map/v1/providers/upstreams` | Set/reset an ordered subset of MAP upstreams for one provider (unauthenticated) |
| PUT | `/map/v1/providers/acquisition` | Set Automatic, Cascade or Direct raster acquisition (unauthenticated) |
| GET | `/<provider-uuid>/<z>/<x>/<y>.png` | Raster image; `Content-Type` reflects PNG/JPEG/WebP bytes (including MAP transfer variants) |
| DELETE | `/cache/<provider-uuid>/<z>/<xmin>/<xmax>/<ymin>/<ymax>` | Number of deleted raster cache entries |
| GET | `/upstream/v1/activity` | Raster and terrain `active`/`queued` counts |
| DELETE | `/upstream/v1/map-tiles` | Cancel outstanding raster downloads |
| DELETE | `/upstream/v1/terrain` | Cancel outstanding terrain downloads |
| GET | `/terrain/v1/datasets` | JSON terrain dataset catalog |
| GET | `/terrain/v2/<dataset>/<z>/<x>/<y>.aowterrain` | Canonical normalized heightfield bytes |
| GET | `/terrain/v1/elevation?latitude=…&longitude=…` | JSON point elevation |
| GET | `/terrain/v1/analysis/grid?dataset=…&west=…&south=…&east=…&north=…&columns=…&rows=…` | `application/vnd.aowis.dem-f32le` |
| GET | `/terrain/v1/native/grid?dataset=…&west=…&south=…&east=…&north=…` | `application/vnd.aowis.native-dem-v1` |
| DELETE | `/terrain/v1/cache/<dataset>/<z>/<xmin>/<xmax>/<ymin>/<ymax>` | Delete normalized tiles in range |
| DELETE | `/terrain/v1/source/<dataset>/<z>/<xmin>/<xmax>/<ymin>/<ymax>` | Delete native COG source cells intersecting range |

In routes, `<provider-uuid>` is an imagery provider UUID (for example, OpenStreetMap's `0381bc44-67e9-5af9-aeb0-023ccba36658`); `<dataset>` is a terrain identifier such as `copernicus-glo30`. The two identifier namespaces are different.

## Service status and activity

```bash
curl -fsS http://127.0.0.1:8122/status
curl -fsS http://127.0.0.1:8122/upstream/v1/activity
```

Activity is JSON with `map_tiles` and `terrain` objects, each containing `active` and `queued` integer counts. These are upstream activity counters, not a complete dump of every admitted terrain job or a memory usage metric.

It also has this server's cascade `instance` ID and an `upstreams` array, one entry per configured MAP upstream: `name`, `transport` (`direct` or `wireguard`), `usable` (`false` when a WireGuard upstream has no tunnel in this process, so it is skipped) and, separately for `map_tiles` and `terrain`, `consecutive_failures`, `cooldown_remaining_ms`, `last_answer_unix_ms`, `last_failure_unix_ms`, `last_error` and the learned upstream `instance`. Only unreachable attempts count as failures; see [Cascading — reachability](map-cascading.md#reachability-cooldown-and-loops).

## Raster map tiles

```bash
curl -f -o tile.png \
  'http://127.0.0.1:8122/0381bc44-67e9-5af9-aeb0-023ccba36658/8/133/86.png'
```

The provider must be configured, enabled and support the requested XYZ zoom. Cached hits are served without upstream fetching; absent tiles may be downloaded if the global/provider/coverage policies permit it. Missing or disallowed raster requests currently map to `400` through the invalid-request path; the raster download queue can return `503`.

By default, eligible cache misses can wait for the asynchronous fetch. To ask for immediate cache-first delivery:

```bash
curl -i 'http://127.0.0.1:8122/0381bc44-67e9-5af9-aeb0-023ccba36658/8/133/86.png?delivery=cache-first'
```

If the tile is already available, the result is `200`. If fetching is in progress, the result may be **`202 Accepted`** with `Map tile is being fetched` instead of holding a waiter. The equivalent request header is `X-AOWIS-Tile-Delivery: cache-first`. This is a *response-delivery preference*, not a prefetch API.

### Raster provider management

```bash
curl -fsS http://127.0.0.1:8122/map/v1/providers
```

The response is a JSON object with a `providers` array; each entry contains `id`, `name`, `url`, `minimum_zoom`, `maximum_zoom`, `enabled`, `remote_fetch_enabled` and `coverage`. Disabled providers are included and configured URLs are visible.

`GET /map/v1/providers/available` provides the combined catalog for downstream
MAP servers and GUI clients. Each entry has the usual provider fields plus
`origin` (`local` or `inherited`), `upstreams` (advertising immediate MAP peers),
`selected_upstreams` (effective ordered routing subset), `acquisition_mode`
(`automatic`, `cascade`, `direct`), `direct_fetch_allowed` (boolean) and
`via` (cascade instance IDs of the MAP servers the definition passed through,
this server first; an entry whose `via` already contains the downstream's own
ID, or has 8 entries, is not inherited).
It retains validated, last-known-good inherited providers when an upstream is
unreachable. Editing via PUT remains **local-only**; it cannot alter inherited
providers or upstream catalogs.

Inherited providers may be disabled *locally* without copying or changing their
upstream-owned definitions. The available catalog still includes disabled
providers with `enabled: false`; tile requests for them are rejected (including
cache hits). This override persists in MAP's AOWIS-CONFIG repository and
survives upstream outages. To disable one inherited provider:

```bash
curl -i -X PUT 'http://127.0.0.1:8122/map/v1/providers/inherited' \
  -H 'Content-Type: application/json' \
  -d '{"id":"<provider-uuid>","enabled":false}'
```

Set `enabled:true` to restore it. No request key is required in this temporary
development mode. It returns `404` for a local or unknown provider and `409` for concurrent
CONFIG changes. `/map/v1/providers` remains the local-only editable catalog.

A PUT replaces **the entire catalog**, not just selected entries:

```bash
curl -i -X PUT 'http://127.0.0.1:8122/map/v1/providers' \
  -H 'Content-Type: application/json' \
  --data-binary '{
    "providers": [{
      "id": "0381bc44-67e9-5af9-aeb0-023ccba36658",
      "name": "OpenStreetMap",
      "url": "https://tile.openstreetmap.org/{z}/{x}/{y}.png",
      "minimum_zoom": 0,
      "maximum_zoom": 19,
      "enabled": true,
      "remote_fetch_enabled": true,
      "coverage": ""
    }]
  }'
```

Up to 100 providers are accepted. The server validates the UUIDs, URL templates and zoom limits before updating the in-memory catalog and atomically saving MAP-owned AOWIS-CONFIG records. It **never rewrites the administrator's `map-server.ini`**. The `providers` array can be intentionally empty. A URL change separates the disk-cache variant so imagery from the previous upstream is not silently reused.

> All MAP management routes currently lack inbound authentication. Apply trusted-client restrictions before exposing them beyond the local machine.

### Provider routing and acquisition

These operations change **this downstream only**, not the upstream MAP servers.
They are currently **unauthenticated**. The server validates upstream names against the advertised provider catalog and
persists the result through MAP-owned AOWIS-CONFIG.

```bash
# Prefer backup only for a provider already advertised by backup:
curl -i -X PUT 'http://127.0.0.1:8122/map/v1/providers/upstreams' \
  -H 'Content-Type: application/json' \
  -d '{"id":"0381bc44-67e9-5af9-aeb0-023ccba36658","upstreams":["backup"]}'

# Forbid the original imagery source for this provider:
curl -i -X PUT 'http://127.0.0.1:8122/map/v1/providers/acquisition' \
  -H 'Content-Type: application/json' \
  -d '{"id":"0381bc44-67e9-5af9-aeb0-023ccba36658","mode":"cascade"}'
```

An empty `upstreams` array **resets to the global upstream order**; it does not
mean "block every upstream". Unknown or repeated names are rejected. Modes:

| `mode` | On an uncached raster tile |
| --- | --- |
| `automatic` | Selected MAP upstreams, then origin **only for local providers** when globally permitted; local default |
| `cascade` | Selected MAP upstreams only; inherited default |
| `direct` | Original source only; forbidden for inherited providers or when direct fetching is globally disabled |

Raster provider modes **do not apply to terrain**, which follows the global
cascade configuration. Mode and route changes apply immediately; existing
cached tiles remain readable for enabled providers. Expected errors include
`400` (invalid JSON/value), `403` (forbidden Direct),
`404` (unknown provider), `409` (stale CONFIG revision), and `503` (managed
settings unavailable). See [Cascading MAP servers](map-cascading.md) for setup
and offline semantics.

## Terrain datasets and normalized tiles

```bash
curl -fsS http://127.0.0.1:8122/terrain/v1/datasets
curl -f -o tile.aowterrain \
  http://127.0.0.1:8122/terrain/v2/copernicus-glo30/8/133/86.aowterrain
```

The dataset catalog describes supported terrain sources, zoom ranges, nominal resolution, datum and default dataset. Copernicus GLO-30 is a 30 m nominal DSM in EGM2008 and supports **on-demand normalized tile generation at zooms 8–14**. Normalized `65 × 65` terrain tiles have content type `application/vnd.aowis.terrain`; they carry their own dataset/XYZ identity and payload CRC. The binary structure is defined in the [tile format specification](terrain-tile-format.md).

A tile missing from the normalized cache can be generated from cached native COGs or newly downloaded source data when permitted. An unavailable tile returns `404`, an upstream fetch failure `502`, and a malformed dataset/address `400`. Corrupt tiles or local provider errors use `500`; disabled/uninitialized terrain uses `503`. **Don't mistake a valid route returning 404 for a successful cache benchmark.**

With `X-AOWIS-Tile-Delivery: cache-first` (or `?delivery=cache-first`), a tile that still needs remote source acquisition is **not** waited for: the server starts (or joins) the acquisition and answers **`202 Accepted`** with `Retry-After: 2`. The acquisition continues when the client disconnects; poll again until `200`. If that acquisition failed, the next poll receives its error once (e.g. `502`), and the poll after that starts a new attempt. Downstream MAP servers always request terrain this way.

## Point elevations

```bash
curl -fsS \
  'http://127.0.0.1:8122/terrain/v1/elevation?latitude=50.1&longitude=8.1'
```

`latitude` and `longitude` are WGS84 decimal degrees. An optional `vertical_datum` may be `native`, `wgs84-ellipsoid`, `egm96` or `egm2008`. The dataset is taken from the configured `terrain/default_dataset` (not from the URL). Response fields include `status`, `elevation_m`, `dataset`, `nominal_resolution_m`, `vertical_datum`, `source_vertical_datum`, `origin`, and the sampled `tile` address. See the [elevation contract](terrain-elevation-contract.md) for stable identifiers, full JSON shape and status mapping.

Only **identity** vertical-datum requests are supported. A requested datum requiring a geoid conversion is rejected (`400`) rather than returning a falsely relabeled height. GLO-30 is a surface model, not surveyed hydraulic elevation.

## Float32 analysis grids

The grid route returns the **native GeoTIFF source pixel containing each output cell center**. It does not resample the quantized 65 × 65 normalized renderer tiles. Copernicus GLO-30 is *RasterPixelIsPoint*: pixel centres lie on whole multiples of the pixel spacing from each 1° cell's north-west corner, so the containing pixel is the one with the nearest centre (in the last half pixel of a cell, the first pixel of the east or south neighbour cell).

```bash
curl -f -o dem.f32le \
  'http://127.0.0.1:8122/terrain/v1/analysis/grid?dataset=copernicus-glo30&west=8.10&south=50.10&east=8.11&north=50.11&columns=512&rows=512'
```

Request bounds are WGS84 degrees in `west,south,east,north` order: `-180 ≤ west < east ≤ 180` and `-85 ≤ south < north ≤ 85`. The request must not cross the antimeridian. `columns` and `rows` must each be in `1..512`. The output cell centres may read at most **16 Copernicus 1° × 1° source cells** (including a neighbour cell reached in the last half pixel of a cell); larger windows return `400`. The `dataset` argument is optional and defaults to `terrain/default_dataset`.

Missing source cells are downloaded only when terrain remote fetching is enabled and the terrain coverage profile permits the grid's box at the dataset's maximum normalized zoom (14 for GLO-30) — the tier that governs native-resolution data. Outside coverage, already cached source cells are still served.

Successful response: **`application/vnd.aowis.dem-f32le`**, unframed little-endian IEEE-754 float32 samples in row-major **north-to-south** order, exactly `columns × rows × 4` bytes (512 × 512 = 1,048,576 bytes). Missing/NoData source cells become quiet NaNs within an otherwise valid window. A wholly unavailable window returns HTTP `404`.

For larger windows, request adjacent subdivisions with cell centers aligned to the same full-grid geometry. The endpoint does not transform EGM2008 elevations into WGS84 ellipsoid heights. The same operation is available in-process through `Aowis::Map::TerrainData::analysisGrid()`.

## Native aligned DEM windows

The native route uses the source GeoTIFF lattice, not a caller-defined
resolution or normalized terrain tiles. Request a geographic envelope;
the server returns the original sample footprints intersecting that envelope.
Cell centres are aligned independently of the envelope. Each accepted window
has one uniform native spacing (which can vary by latitude for GLO-30).

```bash
curl -f -o native.dem \
  'http://127.0.0.1:8122/terrain/v1/native/grid?dataset=copernicus-glo30&west=8.10&south=50.10&east=8.11&north=50.11'
```

The bounds and optional dataset argument have the same meaning and limits as
the analysis-grid endpoint. Do not send columns or rows: native sizes are
chosen by the provider. Each response is limited to 512 samples per axis and
the existing 16-source-cell acquisition limit. Split larger requests into
adjacent windows; deduplicate overlapping sample footprints by their lattice
coordinates. Windows crossing different native sample spacings are rejected
with HTTP 400; absent source coverage needed to establish or verify the
lattice returns 404. NaN samples inside a readable native raster are preserved.
Antimeridian-spanning windows must be split. Download behavior and admission
use the existing analysis-grid worker/cache infrastructure.

Successful response: `application/vnd.aowis.native-dem-v1`. Its binary framing:

1. Four-byte unsigned little-endian length **N** of the UTF-8 JSON metadata.
2. Exactly **N** bytes of compact JSON with fields:
   `dataset`, `horizontal_crs` (EPSG:4326), `vertical_datum` (egm2008 for
   GLO-30), `first_longitude_deg`, `first_latitude_deg`,
   `step_lon_deg`, `step_lat_deg`, `columns`, `rows`, `nodata` (NaN).
3. Exactly `columns * rows * 4` bytes of little-endian IEEE-754 float32
   elevations, row-major north-to-south, in metres in the reported datum.

The first coordinate is the **sample centre**, not the outer cell corner.
For column c and row r the geographic sample position is
`(first_longitude_deg + c * step_lon_deg, first_latitude_deg - r * step_lat_deg)`.
Both steps are positive. Solver cell edges are half a spacing outside their
centres; terrain mesh vertices may be placed directly at the sample centres.
No interpolation, averaging, renderer quantization or vertical datum
conversion is applied. The existing analysis-grid and normalized tile routes
remain unchanged.

In-process callers use `TerrainData::analysisGrid()` with
`TerrainAnalysisGridRequest::native_aligned = true` and maximum output
dimensions (1..512). The returned `native_geometry` is authoritative.

## Cache deletion and upstream cancellation

Delete requests are currently **unauthenticated**:

```bash
curl -i -X DELETE \
  'http://127.0.0.1:8122/terrain/v1/cache/copernicus-glo30/8/133/133/86/86'
```

- Raster cache deletion removes cached raster tiles from an XYZ range; administrator-provisioned **permanent tiles are not deleted**.
- Terrain cache deletion removes normalized `.aowterrain` tiles, which can subsequently be regenerated from still-cached native COGs.
- Terrain source deletion removes the native source cells needed by the specified XYZ range. A 1° source COG can be shared with other terrain tiles, so this may affect future normalization beyond that range.
- `DELETE /upstream/v1/map-tiles` and `DELETE /upstream/v1/terrain` request cancellation of the corresponding upstream operations, not automatic cache deletion.

Raster and terrain deletion run outside the HTTP event loop. Active source file locks and overlapping cache writes can delay deletion. Invalid deletion requests return `400`; errors may return `500`; admission pressure may produce `503`.

## Response and safety notes

| Status | Typical meaning |
| --- | --- |
| `200` | Requested response completed |
| `202` | Cache-first raster tile still being downloaded (`Retry-After: 1`; a tile only being read from disk is answered directly), or cache-first terrain tile being acquired |
| `400` | Bad parameters, invalid raster request or unsupported datum conversion |
| `403` | Requested acquisition mode forbidden by administrator policy |
| `409` | Concurrent CONFIG edit conflict or cascade-loop rejection |
| `404` | Requested terrain/source data unavailable |
| `500` | Local provider, cache or internal failure |
| `502` | Remote terrain source acquisition failure |
| `503` | Disabled terrain, uninitialized subsystem or admission overload |
| `508` | Raster request with a cyclic MAP cascade trace |

Raster tile, terrain tile and provider-catalog responses carry `X-AOWIS-Instance` (this server's cascade instance ID), whatever their status. Admission-overload `503` responses additionally carry `X-AOWIS-Upstream-Status: busy`. Downstream MAP servers use both to tell an answer about one tile from an unreachable upstream.

Cache hits remain usable in offline mode. Separate `downloads/remote_fetch_enabled` and `terrain/remote_fetch_enabled` switches control **new** upstream acquisition. An explicit geographical coverage policy restricts downloads, not what cached data may be served.
