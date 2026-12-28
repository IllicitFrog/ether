// Recipe spaces: books, tags, scrape/import/export and the picture store.

import { asArr, asObj, mediaSrc, req } from './core';

export interface NutritionRow {
  label: string;
  value: string;
}

export interface Recipe {
  id: string;
  book_ids: string[];
  title: string;
  description: string;
  ingredients: string[];
  steps: string[];
  tags: string[];
  servings: string;
  prep_minutes: number | null;
  cook_minutes: number | null;
  source_url: string;
  // Slideshow pictures; the first one is the thumbnail everywhere.
  image_urls: string[];
  nutrition: NutritionRow[];
  author: string;
  created_at: string;
  can_delete: boolean;
  can_edit: boolean;
}

export interface RecipeBook {
  id: string;
  name: string;
  recipes: number;
}

export interface RecipeTag {
  tag: string;
  recipes: number;
}

export interface RecipeImportReport {
  format: string;
  imported: number;
  images: number;
  skipped: string[];
  failed: Array<{ title: string; error: string }>;
}

// Thumbnail variant of an internal recipe image URL: the card grid and the
// picture manager must not pull multi-megabyte originals per tile. External
// links pass through (the browser fetches them directly).
export function recipeThumbSrc(url: string, size: 256 | 1024): string {
  if (!/^\/api\/v1\/spaces\/[^/]+\/recipe-images\/[0-9a-f-]{36}$/.test(url)) return mediaSrc(url);
  return mediaSrc(`${url}/thumb?size=${size}`);
}

function recipe(value: unknown): Recipe {
  const o = asObj(value);
  return {
    id: String(o.id ?? ''),
    book_ids: asArr(o.book_ids).map((v) => String(v ?? '')),
    title: String(o.title ?? ''),
    description: String(o.description ?? ''),
    ingredients: asArr(o.ingredients).map((v) => String(v ?? '')),
    steps: asArr(o.steps).map((v) => String(v ?? '')),
    tags: asArr(o.tags).map((v) => String(v ?? '')),
    servings: String(o.servings ?? ''),
    prep_minutes: typeof o.prep_minutes === 'number' ? o.prep_minutes : null,
    cook_minutes: typeof o.cook_minutes === 'number' ? o.cook_minutes : null,
    source_url: String(o.source_url ?? ''),
    image_urls: asArr(o.image_urls).map((v) => String(v ?? '')),
    nutrition: asArr(o.nutrition).map((v) => {
      const row = asObj(v);
      return { label: String(row.label ?? ''), value: String(row.value ?? '') };
    }),
    author: String(o.author ?? ''),
    created_at: String(o.created_at ?? ''),
    can_delete: Boolean(o.can_delete),
    can_edit: Boolean(o.can_edit),
  };
}

function recipePayload(input: Partial<Recipe> & { title: string }): Record<string, unknown> {
  return {
    title: input.title,
    ...(input.book_ids ? { book_ids: input.book_ids } : {}),
    ...(input.description ? { description: input.description } : {}),
    ...(input.ingredients && input.ingredients.length > 0 ? { ingredients: input.ingredients } : {}),
    ...(input.steps && input.steps.length > 0 ? { steps: input.steps } : {}),
    ...(input.tags && input.tags.length > 0
      ? { tags: input.tags.map((t) => t.toLowerCase().trim()).filter(Boolean) } : {}),
    ...(input.servings ? { servings: input.servings } : {}),
    ...(input.prep_minutes != null ? { prep_minutes: input.prep_minutes } : {}),
    ...(input.cook_minutes != null ? { cook_minutes: input.cook_minutes } : {}),
    ...(input.source_url !== undefined ? { source_url: input.source_url } : {}),
    ...(input.image_urls !== undefined ? { image_urls: input.image_urls } : {}),
    ...(input.nutrition !== undefined ? { nutrition: input.nutrition } : {}),
  };
}

export const recipesApi = {
  async listRecipes(
    spaceId: string,
    opts: { q?: string; tag?: string; book?: string } = {},
  ): Promise<Recipe[]> {
    const params = new URLSearchParams();
    if (opts.q) params.set('q', opts.q);
    if (opts.tag) params.set('tag', opts.tag);
    if (opts.book) params.set('book', opts.book);
    const suffix = params.size > 0 ? `?${params.toString()}` : '';
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/recipes${suffix}`)).map(recipe);
  },
  async createRecipe(
    spaceId: string,
    input: Partial<Recipe> & { title: string },
  ): Promise<Recipe> {
    return recipe(await req('POST', `/api/v1/spaces/${spaceId}/recipes`, recipePayload(input)));
  },
  async getRecipe(spaceId: string, recipeId: string): Promise<Recipe> {
    return recipe(await req('GET', `/api/v1/spaces/${spaceId}/recipes/${recipeId}`));
  },
  async updateRecipe(
    spaceId: string,
    recipeId: string,
    input: Partial<Recipe> & { title: string },
  ): Promise<Recipe> {
    return recipe(await req('PUT', `/api/v1/spaces/${spaceId}/recipes/${recipeId}`,
      recipePayload(input)));
  },
  async deleteRecipe(spaceId: string, recipeId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/recipes/${recipeId}`);
  },
  // Uploads picture bytes and returns the internal URL to store on the recipe.
  async uploadRecipeImage(spaceId: string, file: File): Promise<string> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/recipe-images`, undefined,
      { raw: file, headers: { 'Content-Type': file.type || 'application/octet-stream' } }));
    return String(o.url ?? '');
  },
  // Downloads a pasted image link server-side (public hosts only) and stores
  // it like an upload — hotlinks rot into broken pictures on stored recipes.
  async fetchRecipeImage(spaceId: string, url: string): Promise<string> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/recipe-images/fetch`, { url }));
    return String(o.url ?? '');
  },
  // Whole-space recipe bundles: export streams an ether-recipes zip;
  // import accepts ether, Recipya, Mealie and Tandoor exports.
  async exportRecipes(spaceId: string): Promise<Response> {
    return (await req('GET', `/api/v1/spaces/${spaceId}/recipes/export`, undefined,
      { stream: true })) as Response;
  },
  async importRecipes(spaceId: string, file: File): Promise<RecipeImportReport> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/recipes/import`, undefined,
      { raw: file, headers: { 'Content-Type': 'application/zip' } }));
    return {
      format: String(o.format ?? ''),
      imported: Number(o.imported ?? 0),
      images: Number(o.images ?? 0),
      skipped: asArr(o.skipped).map((t) => String(t)),
      failed: asArr(o.failed).map((f) => {
        const fo = asObj(f);
        return { title: String(fo.title ?? ''), error: String(fo.error ?? '') };
      }),
    };
  },
  async scrapeRecipe(
    spaceId: string,
    url: string,
    opts: { book_ids?: string[] } = {},
  ): Promise<Recipe> {
    return recipe(await req('POST', `/api/v1/spaces/${spaceId}/recipes/scrape`, {
      url,
      ...(opts.book_ids && opts.book_ids.length > 0 ? { book_ids: opts.book_ids } : {}),
    }));
  },
  async listRecipeBooks(spaceId: string): Promise<RecipeBook[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/recipe-books`)).map((v) => {
      const o = asObj(v);
      return { id: String(o.id ?? ''), name: String(o.name ?? ''), recipes: Number(o.recipes ?? 0) };
    });
  },
  async createRecipeBook(spaceId: string, name: string): Promise<RecipeBook> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/recipe-books`, { name }));
    return { id: String(o.id ?? ''), name: String(o.name ?? ''), recipes: Number(o.recipes ?? 0) };
  },
  async listRecipeTags(spaceId: string): Promise<RecipeTag[]> {
    return asArr(await req('GET', `/api/v1/spaces/${spaceId}/recipe-tags`)).map((v) => {
      const o = asObj(v);
      return { tag: String(o.tag ?? ''), recipes: Number(o.recipes ?? 0) };
    });
  },
  // Renaming onto an existing tag merges them; returns affected recipe count.
  async renameRecipeTag(spaceId: string, from: string, to: string): Promise<number> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/recipe-tags/rename`,
      { from, to }));
    return Number(o.renamed ?? 0);
  },
  async deleteRecipeTag(spaceId: string, tag: string): Promise<number> {
    const o = asObj(await req('POST', `/api/v1/spaces/${spaceId}/recipe-tags/delete`, { tag }));
    return Number(o.deleted ?? 0);
  },
  async deleteRecipeBook(spaceId: string, bookId: string): Promise<void> {
    await req('DELETE', `/api/v1/spaces/${spaceId}/recipe-books/${bookId}`);
  },
};
