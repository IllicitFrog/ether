---
sidebar_position: 8
---

# Recipe import & export

Recipe spaces can move in and out of Ether as zip bundles. Both directions
live in the server; any client (web, CLI, scripts) uses the same endpoints:

- **Export**: `GET /api/v1/spaces/{sid}/recipes/export` — streams
  `ether-recipes-<space>.zip` (space read access required).
- **Import**: `POST /api/v1/spaces/{sid}/recipes/import` — body is the zip
  (space write access required; the route carries a 256 MiB body-cap
  override on the listener). Import is best-effort per recipe: recipes whose
  title already exists in the space are skipped, per-recipe failures are
  reported, and the response carries
  `{format, imported, images, skipped, failed}`.

In the web UI both live in the recipes header (Export / Import).

## The ether-recipes bundle

```
manifest.json                     format, version, generator, count, books
recipes/0001-<slug>.json          schema.org Recipe JSON-LD per recipe
recipes/<slug>/image-N.<ext>      uploaded images (referenced by the JSON)
```

`manifest.json`:

```json
{"format": "ether-recipes", "version": 1, "generator": "etherd 0.2.0",
 "count": 2, "exported_at": "...",
 "books": [{"name": "Desserts", "recipes": ["0001-waffles"]}]}
```

Field mapping follows schema.org: `name`/`description`/`recipeIngredient`/
`recipeInstructions` (HowToStep)/`recipeYield`/`prepTime`/`cookTime` (ISO
durations)/`keywords` (tags)/`url` (source)/`nutrition`/`image`. Books are
Ether-specific and ride the manifest; tags that come from a recipe category
or cuisine are plain keywords on import.

## Supported import formats

Detection is marker-based — no app selection needed:

| Format | Marker | Notes |
|---|---|---|
| ether-recipes | `manifest.json` with `format: ether-recipes` | full round-trip incl. books |
| Recipya | `<title>/recipe.json` (schema.org) + sibling images | the `image` URL pointing at the old server is ignored; the sibling files upload instead |
| Mealie | `<slug>.json` with `recipeIngredient`/`recipeInstructions` (+ `images/<slug>/`) | ingredient `display` strings, `orgURL` → source |
| Tandoor | `.yaml` files | `working_time`→prep, `waiting_time`→cook; nested ingredient maps flatten to text |

A zip with none of these markers is refused with 400.

## Limits

4000 archive entries, 32 MiB per image, 256 MiB request body (the import
override), 2000 recipes per export, at most 8 images per recipe (matching
the manual create path).
