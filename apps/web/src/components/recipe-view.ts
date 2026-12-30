// Recipe book view for recipe spaces: cards with tags, book collections,
// search, scraping recipes straight from popular sites, a per-recipe page at
// #/s/:space/r/:recipe and a full-page editor (also used for creating).

import DOMPurify from 'dompurify';
import { api, recipeThumbSrc, safeUrl, saveAs, type NutritionRow, type Recipe, type RecipeBook, type RecipeTag } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { go, sharedTag } from './app-shell';
import { confirmDialog, promptDialog } from './dialog';
import { authorizeBoardImages, createRichEditor } from './rich-editor';
import { toast } from './toast';

const mins = (n: number | null): string | null =>
  n == null ? null : `${n} min`;

// Notes are rich text (the board's editor). Anything without a markup tag is
// a legacy plain-text note: escape it and keep its line breaks visible.
const NOTES_TAG = /<(p|br|div|strong|em|b|i|u|s|strike|del|code|pre|blockquote|ul|ol|li|a|h[123]|img|table|thead|tbody|tr|th|td|hr)\b/i;

function notesToHtml(description: string): string {
  if (NOTES_TAG.test(description)) {
    return description;
  }
  return description
    .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
    .replace(/\n/g, '<br>');
}

function renderNotes(description: string): HTMLElement | null {
  if (!description.trim()) {
    return null;
  }
  const box = h('div', { class: 'recipe-notes board-md' });
  // Same contract as board bodies: sanitize before the DOM, restrictive
  // allowlist (synced with rich-editor's RICH_SANITIZE — defaults keep
  // class/style, enough to fake app chrome), then harden links and
  // authorize embedded node images for this viewer.
  box.innerHTML = DOMPurify.sanitize(notesToHtml(description), {
    ALLOWED_TAGS: ['p', 'br', 'div', 'strong', 'em', 'b', 'i', 'u', 's', 'strike', 'del',
                   'code', 'pre', 'blockquote', 'ul', 'ol', 'li', 'a', 'img', 'h1', 'h2',
                   'h3', 'table', 'thead', 'tbody', 'tr', 'th', 'td', 'hr'],
    ALLOWED_ATTR: ['href', 'src', 'alt', 'title', 'target', 'rel'],
    ADD_ATTR: ['target'],
  });
  box.querySelectorAll('a[href]').forEach(a => {
    (a as HTMLAnchorElement).target = '_blank';
    (a as HTMLAnchorElement).rel = 'noopener noreferrer';
  });
  authorizeBoardImages(box);
  return box;
}

// Durations over an hour read in h/min ("1 h 15 min") on the card line.
const duration = (n: number): string =>
  n >= 60 ? `${Math.floor(n / 60)} h${n % 60 > 0 ? ` ${n % 60} min` : ''}` : `${n} min`;

function recipeMeta(r: Recipe): string {
  const parts: string[] = [];
  if (r.prep_minutes != null) parts.push(`prep ${duration(r.prep_minutes)}`);
  if (r.cook_minutes != null) parts.push(`cook ${duration(r.cook_minutes)}`);
  const servings = r.servings?.trim();
  if (servings) {
    // A numeric value gains the verb; a scraped "4 servings" shows as-is
    // rather than doubling up as "serves 4 servings".
    parts.push(/^\d+$/.test(servings) ? `serves ${servings}` : servings);
  }
  return parts.join(' · ');
}

// The nutrient set every recipe shows, in display order; unknown values
// display as 0. Stored rows fold onto a canonical nutrient (case/plural
// folded, import aliases included) so "Fats" never doubles "fat"; rows
// outside the set are kept and appended.
const NUTRIENTS = [
  'calories', 'protein', 'fat', 'saturated fat', 'carbs', 'fiber',
  'sugar', 'sodium', 'cholesterol',
] as const;

const NUTRIENT_ALIASES: Record<string, string> = {
  calorie: 'calories', protein: 'protein', fat: 'fat', totalfat: 'fat',
  saturatedfat: 'saturated fat', unsaturatedfat: 'unsaturated fat',
  carb: 'carbs', carbohydrate: 'carbs', fiber: 'fiber', fibre: 'fiber',
  dietaryfiber: 'fiber', dietaryfibre: 'fiber', sugar: 'sugar', sodium: 'sodium',
  cholesterol: 'cholesterol', servingsize: 'serving size',
};

// Fold ignores separators too, so camelCase imports ("saturatedFats") land
// on the canonical label instead of slipping through as a duplicate row.
function canonicalNutrient(label: string): string | null {
  const fold = label.trim().toLowerCase().replace(/[^a-z0-9]/g, '').replace(/s$/, '');
  return NUTRIENT_ALIASES[fold] ?? null;
}

function nutritionDisplay(rows: NutritionRow[]): { label: string; value: string }[] {
  const out: { label: string; value: string }[] =
    NUTRIENTS.map((label) => ({ label, value: '0' }));
  const slot = new Map(out.map((row, i) => [row.label, i] as const));
  for (const row of rows) {
    const canonical = canonicalNutrient(row.label);
    const i = canonical != null ? slot.get(canonical) : undefined;
    if (i != null) {
      // The known set shows every nutrient; the first real value wins over
      // the zero (legacy rows may carry "Fats" next to canonical "fat").
      if (out[i].value === '0' && row.value) {
        out[i].value = row.value;
      }
    } else {
      // Extra nutrients keep their own row, under the cleaned label when
      // one exists ("unsaturatedFats" -> "unsaturated fat").
      out.push({ label: canonical ?? row.label, value: row.value || '0' });
    }
  }
  return out;
}

// Toggle-chip picker for the books a recipe is filed into (many allowed).
function booksPicker(books: RecipeBook[], picked: Set<string>): HTMLElement {
  const box = h('div', { class: 'books-picker' });
  if (books.length === 0) {
    box.append(h('span', { class: 'p-muted' }, 'No books yet — create one with “New book”.'));
    return box;
  }
  for (const b of books) {
    const chip = h('button', {
      type: 'button',
      class: `chip${picked.has(b.id) ? ' active' : ''}`,
      onClick: () => {
        if (picked.has(b.id)) picked.delete(b.id);
        else picked.add(b.id);
        chip.classList.toggle('active', picked.has(b.id));
      },
    }, b.name);
    box.append(chip);
  }
  return box;
}

function scrapeDialog(books: RecipeBook[]): Promise<{ url: string; book_ids: string[] } | null> {
  return new Promise((resolve) => {
    const url = h('input', {
      type: 'url', placeholder: 'https://www.allrecipes.com/recipe/…',
    }) as HTMLInputElement;
    const picked = new Set<string>();
    const errorBox = h('div', { class: 'form-error' });
    const submit = h('button', { class: 'btn primary', type: 'submit' }, 'Scrape');
    const done = (value: { url: string; book_ids: string[] } | null) => {
      backdrop.remove();
      resolve(value);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        if (!url.value.trim().startsWith('http')) {
          errorBox.textContent = 'Please paste a recipe URL (https://…).';
          return;
        }
        submit.setAttribute('disabled', 'true');
        submit.textContent = 'Fetching…';
        done({ url: url.value.trim(), book_ids: [...picked] });
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Recipe URL'), url),
      h('div', { class: 'field' }, h('label', null, 'Save into books'), booksPicker(books, picked)),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        submit));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, 'Scrape a recipe')), form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    url.focus();
  });
}

// Import recipes from a zip bundle: ether-recipes exports plus the native
// exports of Recipya, Mealie and Tandoor. The dialog explains the scope and
// demands an explicit Import click — mass imports are not easily undone.
function importDialog(): Promise<File | null> {
  return new Promise((resolve) => {
    let picked: File | null = null;
    const backdrop = h('div', { class: 'modal-backdrop' });
    const done = (value: File | null): void => {
      backdrop.remove();
      resolve(value);
    };
    const fileInput = h('input', { type: 'file', accept: '.zip' }) as HTMLInputElement;
    fileInput.addEventListener('change', () => {
      picked = fileInput.files?.[0] ?? null;
      chosen.textContent = picked ? picked.name : 'No file selected';
      if (picked) {
        submit.removeAttribute('disabled');
      } else {
        submit.setAttribute('disabled', 'true');
      }
    });
    const chosen = h('span', { class: 'p-muted' }, 'No file selected');
    const choose = h('button', { class: 'btn', type: 'button' }, 'Choose file…');
    choose.addEventListener('click', () => fileInput.click());
    const errorBox = h('div', { class: 'form-error' });
    const submit = h('button', { class: 'btn primary', type: 'submit', disabled: true },
      'Import');
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        if (picked == null) {
          errorBox.textContent = 'Choose a .zip export first.';
          return;
        }
        submit.textContent = 'Importing…';
        done(picked);
      },
    },
      h('p', { class: 'p-muted' },
        'Supported: ether-recipes bundles and the native exports of Recipya, ',
        'Mealie and Tandoor. Images are imported together with the recipes.'),
      h('p', { class: 'p-muted' },
        'Recipes whose title already exists in this space are skipped. ',
        'An import cannot be undone in bulk — double-check the file.'),
      h('div', { class: 'field' }, h('label', null, 'Export archive (.zip)'),
        h('div', { class: 'row-between' }, choose, chosen)),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        submit));
    backdrop.append(h('div', { class: 'modal' },
      h('div', { class: 'modal-head' }, h('h2', null, 'Import recipes')), form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
  });
}

// Per-space tag manager: renaming onto an existing tag merges them; delete
// strips the tag from every recipe. onChanged refreshes the list view.
function manageTagsDialog(spaceId: string, onChanged: () => void): void {
  void (async () => {
    const backdrop = h('div', { class: 'modal-backdrop' });
    const list = h('div', { class: 'tag-manager-list' });

    const row = (entry: RecipeTag, reload: () => Promise<void>) => {
      const input = h('input', {
        class: 'input', type: 'text', value: entry.tag,
        placeholder: 'new name (Enter to merge)',
      }) as HTMLInputElement;
      const commit = async () => {
        const to = input.value.trim();
        if (!to || to === entry.tag) return;
        try {
          const affected = await api.renameRecipeTag(spaceId, entry.tag, to);
          toast(`Tag renamed on ${affected} recipe${affected === 1 ? '' : 's'}`, 'success');
          onChanged();
          await reload();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      };
      input.addEventListener('keydown', (ev) => {
        if (ev.key === 'Enter') {
          ev.preventDefault();
          void commit();
        }
      });
      const del = h('button', {
        class: 'btn soft danger-hover', title: 'Delete tag',
        'aria-label': `Delete tag ${entry.tag}`,
      }, icon('trash'));
      del.addEventListener('click', async () => {
        const ok = await confirmDialog('Delete tag',
          `“${entry.tag}” is removed from ${entry.recipes} recipe${entry.recipes === 1 ? '' : 's'}.`,
          'Delete');
        if (!ok) return;
        try {
          await api.deleteRecipeTag(spaceId, entry.tag);
          toast(`Tag “${entry.tag}” deleted`, 'success');
          onChanged();
          await reload();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      return h('div', { class: 'tag-manager-row' },
        h('span', { class: 'tag-manager-name' }, entry.tag,
          h('span', { class: 'p-muted' }, ` · ${entry.recipes}`)),
        input, del);
    };

    const reload = async () => {
      const tags = await api.listRecipeTags(spaceId);
      list.replaceChildren(...(tags.length > 0
        ? tags.map((entry) => row(entry, reload))
        : [h('p', { class: 'p-muted' }, 'No tags in this space yet.')]));
    };

    const close = h('button', { class: 'btn', type: 'button' }, 'Done');
    close.addEventListener('click', () => backdrop.remove());
    backdrop.append(h('div', { class: 'modal tag-manager' },
      h('div', { class: 'modal-head' }, h('h2', null, 'Manage tags')),
      list,
      h('div', { class: 'row-between' }, close)));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) backdrop.remove();
    });
    document.body.append(backdrop);
    await reload();
  })();
}

export async function recipeView(main: HTMLElement, spaceId: string): Promise<void> {
  const body = h('div', { class: 'recipes' });
  let recipes: Recipe[] = [];
  let books: RecipeBook[] = [];
  let filter = { q: '', tag: '', book: 'all' };
  let searchTimer = 0;
  const search = h('input', {
    type: 'search',
    placeholder: 'Search recipes…',
    onInput: () => {
      filter.q = search.value.trim();
      window.clearTimeout(searchTimer);
      searchTimer = window.setTimeout(() => void refresh(true), 300);
    },
  }) as HTMLInputElement;

  const bookChips = () => {
    const chips = h('div', { class: 'recipe-filter-row' });
    const chip = (label: string, value: string, extra?: HTMLElement) => {
      const btn = h('button', {
        class: `chip${filter.book === value ? ' active' : ''}`,
        onClick: () => {
          filter.book = value;
          void refresh();
        },
      }, label);
      if (extra != null) {
        const wrap = h('span', { class: 'chip-wrap' }, btn, extra);
        return wrap;
      }
      return btn;
    };
    chips.append(chip('All recipes', 'all'));
    chips.append(chip('Unfiled', 'none'));
    for (const book of books) {
      const del = h('button', {
        class: 'chip-del',
        title: `Delete book “${book.name}”`,
        'aria-label': `Delete book ${book.name}`,
      }, icon('close'));
      del.addEventListener('click', async (ev) => {
        ev.stopPropagation();
        const ok = await confirmDialog('Delete book',
          `Recipes in “${book.name}” stay put — they just leave this book.`, 'Delete');
        if (!ok) return;
        try {
          await api.deleteRecipeBook(spaceId, book.id);
          toast(`Book “${book.name}” deleted`, 'success');
          if (filter.book === book.id) filter.book = 'all';
          await refresh();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      });
      chips.append(chip(`${book.name} (${book.recipes})`, book.id, del));
    }
    return chips;
  };

  const tagChips = () => {
    const all = new Map<string, number>();
    for (const r of recipes) {
      for (const t of r.tags) all.set(t, (all.get(t) ?? 0) + 1);
    }
    const tags = [...all.entries()].sort((a, b) => b[1] - a[1]).slice(0, 24);
    if (tags.length === 0) return null;
    const chips = h('div', { class: 'recipe-filter-row' });
    for (const [tag, count] of tags) {
      chips.append(h('button', {
        class: `chip tag${filter.tag === tag ? ' active' : ''}`,
        onClick: () => {
          filter.tag = filter.tag === tag ? '' : tag;
          void refresh();
        },
      }, `${tag} (${count})`));
    }
    chips.append(h('button', {
      class: 'icon-btn', title: 'Manage tags', 'aria-label': 'Manage tags',
      onClick: () => manageTagsDialog(spaceId, () => {
        filter.tag = '';
        void refresh();
      }),
    }, icon('gear')));
    return chips;
  };

  // The first picture doubles as the card thumbnail.
  const card = (r: Recipe) => {
    const meta = recipeMeta(r);
    const thumb = r.image_urls[0];
    return h('article', {
      class: 'card recipe-card',
      onClick: () => { location.hash = `#/s/${spaceId}/r/${r.id}`; },
    },
      thumb
        ? h('div', { class: 'recipe-card-img' },
          h('img', { src: recipeThumbSrc(thumb, 256), alt: r.title, loading: 'lazy' }))
        : h('div', { class: 'recipe-card-img empty' }, icon('photo')),
      h('div', { class: 'recipe-card-body' },
        h('h3', { class: 'recipe-card-title' }, r.title),
        meta ? h('span', { class: 'p-muted recipe-card-meta' }, meta) : null,
        r.tags.length > 0
          ? h('div', { class: 'recipe-tags' },
            ...r.tags.map((t) => h('span', { class: 'p-badge' }, t)))
          : null));
  };

  const render = () => {
    const newBook = h('button', { class: 'btn soft' }, icon('plus'), 'New book');
    newBook.addEventListener('click', async () => {
      const name = await promptDialog('New book', 'Book name (e.g. Desserts)');
      if (!name) return;
      try {
        await api.createRecipeBook(spaceId, name);
        toast(`Book “${name}” created`, 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    const scrape = h('button', { class: 'btn soft' }, icon('link'), 'Scrape URL');
    scrape.addEventListener('click', async () => {
      const picked = await scrapeDialog(books);
      if (!picked) return;
      toast('Fetching recipe…');
      try {
        const r = await api.scrapeRecipe(spaceId, picked.url, { book_ids: picked.book_ids });
        toast(`Scraped “${r.title}”`, 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    const create = h('button', { class: 'btn primary' }, icon('plus'), 'New recipe');
    create.addEventListener('click', () => go(`#/s/${spaceId}/r/new`));

    // Whole-space bundles: export downloads an ether-recipes zip; import
    // accepts ether, Recipya, Mealie and Tandoor exports (server-side
    // adapters — see docs/recipes-import-export.md).
    const exportBtn = h('button', { class: 'btn soft' }, icon('download'), 'Export');
    exportBtn.addEventListener('click', async () => {
      try {
        const saved = await saveAs(`ether-recipes-${spaceId.slice(0, 8)}.zip`,
          () => api.exportRecipes(spaceId));
        if (saved) {
          toast('Exported', 'success');
        }
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    const importBtn = h('button', { class: 'btn soft' }, icon('upload'), 'Import');
    importBtn.addEventListener('click', () => {
      void (async () => {
        const file = await importDialog();
        if (!file) return;
        toast('Importing…');
        try {
          const report = await api.importRecipes(spaceId, file);
          toast(`Imported ${report.imported} recipe${report.imported === 1 ? '' : 's'} `
            + `(${report.images} image${report.images === 1 ? '' : 's'}), `
            + `skipped ${report.skipped.length}, failed ${report.failed.length}`, 'success');
          if (report.failed.length > 0) {
            const lines = report.failed
              .map((f) => `“${f.title}”: ${f.error}`).join('\n');
            await confirmDialog('Some recipes failed to import', lines, 'OK');
          }
          await refresh();
        } catch (err) {
          toast((err as Error).message, 'error');
        }
      })();
    });

    const tagsRow = tagChips();
    body.replaceChildren(
      h('div', { class: 'recipe-head' },
        h('h1', { class: 'page-title' }, 'Recipes'),
        sharedTag(spaceId),
        h('span', { class: 'spacer' }),
        h('div', { class: 'recipe-search' }, icon('search'), search),
        exportBtn,
        importBtn,
        newBook, scrape, create),
      bookChips(),
      ...(tagsRow ? [tagsRow] : []),
      recipes.length > 0
        ? h('div', { class: 'recipe-grid' }, ...recipes.map(card))
        : h('div', { class: 'empty-state' }, icon('photo'),
          h('strong', null, 'No recipes here yet'),
          h('span', { class: 'drop-hint' },
            'Add one by hand, or paste a URL from a recipe site to scrape it.')));
  };

  async function refresh(keepFocus = false): Promise<void> {
    const [list, bookList] = await Promise.all([
      api.listRecipes(spaceId, {
        q: filter.q || undefined,
        tag: filter.tag || undefined,
        book: filter.book === 'all' ? undefined : filter.book,
      }),
      api.listRecipeBooks(spaceId),
    ]);
    recipes = list;
    books = bookList;
    render();
    if (!keepFocus) search.value = filter.q;
  }

  await refresh();
  clear(main);
  main.append(body);
}

// Square slideshow with arrows and dots; single image hides the controls.
function slideshow(urls: string[], alt: string): HTMLElement {
  const box = h('div', { class: 'recipe-slideshow' });
  if (urls.length === 0) {
    box.classList.add('empty');
    box.append(icon('photo'));
    return box;
  }
  let index = 0;
  const stage = h('div', { class: 'recipe-slide' });
  const dots = h('div', { class: 'recipe-slide-dots' });
  const show = () => {
    stage.replaceChildren(h('img', { src: recipeThumbSrc(urls[index], 1024), alt }));
    dots.replaceChildren(...urls.map((_, i) => h('button', {
      class: `recipe-slide-dot${i === index ? ' on' : ''}`,
      'aria-label': `Picture ${i + 1}`,
      onClick: () => { index = i; show(); },
    })));
    prev.style.display = urls.length > 1 ? '' : 'none';
    next.style.display = urls.length > 1 ? '' : 'none';
  };
  const prev = h('button', {
    class: 'recipe-slide-nav prev', 'aria-label': 'Previous picture',
    onClick: () => { index = (index - 1 + urls.length) % urls.length; show(); },
  }, icon('chevronLeft'));
  const next = h('button', {
    class: 'recipe-slide-nav next', 'aria-label': 'Next picture',
    onClick: () => { index = (index + 1) % urls.length; show(); },
  }, icon('chevron'));
  box.append(stage, prev, next, dots);
  show();
  return box;
}

// Single recipe page: #/s/:space/r/:recipe — full-width layout with the
// square picture top-left, times/books/nutrition/source beside it,
// ingredients and steps underneath, notes full-width at the bottom.
export async function recipePageView(main: HTMLElement, spaceId: string, recipeId: string): Promise<void> {
  const body = h('div', { class: 'recipes recipe-page' });

  async function render(): Promise<void> {
    const [r, books] = await Promise.all([
      api.getRecipe(spaceId, recipeId),
      api.listRecipeBooks(spaceId),
    ]);
    const bookNames = books
      .filter((b) => r.book_ids.includes(b.id))
      .map((b) => b.name);

    const editBtn = h('button', { class: 'btn soft' }, icon('restore'), 'Edit');
    editBtn.addEventListener('click', () => go(`#/s/${spaceId}/r/${recipeId}/edit`));
    const deleteBtn = h('button', { class: 'btn soft danger-hover' }, icon('trash'), 'Delete');
    deleteBtn.addEventListener('click', async () => {
      const ok = await confirmDialog('Delete recipe', `“${r.title}” will be deleted.`, 'Delete');
      if (!ok) return;
      try {
        await api.deleteRecipe(spaceId, recipeId);
        toast('Recipe deleted', 'success');
        go(`#/s/${spaceId}`);
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });

    const back = h('button', { class: 'btn ghost' }, icon('chevronLeft'), 'Recipes');
    back.addEventListener('click', () => go(`#/s/${spaceId}`));

    const stat = (label: string, value: string | null | undefined): HTMLElement | null =>
      value ? h('div', { class: 'recipe-stat' },
        h('span', { class: 'recipe-stat-label' }, label),
        h('span', { class: 'recipe-stat-value' }, value)) : null;

    body.replaceChildren(
      h('div', { class: 'page-head' },
        back,
        h('h1', { class: 'page-title' }, r.title),
        h('span', { class: 'spacer' }),
        ...(r.can_edit ? [editBtn] : []),
        ...(r.can_delete ? [deleteBtn] : [])),
      h('div', { class: 'card recipe-layout' },
        h('div', { class: 'recipe-layout-pics' },
          slideshow(r.image_urls, r.title)),
        h('div', { class: 'recipe-layout-info' },
          h('div', { class: 'recipe-facts' },
            stat('Prep', mins(r.prep_minutes)),
            stat('Cook', mins(r.cook_minutes)),
            stat('Servings', r.servings || null),
            stat('By', r.author)),
          bookNames.length > 0
            ? h('div', { class: 'recipe-tags' },
              ...bookNames.map((name) => h('span', { class: 'p-badge book' }, name)))
            : null,
          r.tags.length > 0
            ? h('div', { class: 'recipe-tags' },
              ...r.tags.map((t) => h('span', { class: 'p-badge' }, t)))
            : null,
          h('div', { class: 'recipe-nutrition' },
            ...nutritionDisplay(r.nutrition).map((row) =>
              h('div', { class: 'nutri-row' },
                h('span', { class: 'nutri-label' }, row.label),
                h('span', { class: 'nutri-value' }, row.value)))),
          r.source_url
            ? h('a', { class: 'recipe-source', href: safeUrl(r.source_url), target: '_blank', rel: 'noopener noreferrer' },
              'View original recipe ↗')
            : null),
        h('div', { class: 'recipe-layout-ingredients' },
          h('h3', null, 'Ingredients'),
          h('ul', { class: 'recipe-ing' },
            ...r.ingredients.map((i) => h('li', null, i)))),
        h('div', { class: 'recipe-layout-steps' },
          h('h3', null, 'Steps'),
          h('ol', { class: 'recipe-steps' },
            ...r.steps.map((s) => h('li', null, s)))),
        r.description.trim()
          ? h('div', { class: 'recipe-layout-notes' }, renderNotes(r.description))
          : null));
  }

  try {
    await render();
  } catch (err) {
    clear(main);
    main.append(h('div', { class: 'empty-state' }, icon('photo'),
      h('strong', null, 'Recipe not found'),
      h('span', { class: 'drop-hint' }, (err as Error).message)));
    return;
  }
  clear(main);
  main.append(body);
}

// Per-item editor for ingredients/steps: one row per item with move and
// remove controls, plus add. Enter starts a new item below; pasting
// multiline text splits into items.
function itemsEditor(label: string, initial: string[], placeholder: string): { box: HTMLElement; values: () => string[] } {
  let items: string[] = [...initial];
  const list = h('div', { class: 'item-list' });
  const sync = (focus?: HTMLTextAreaElement) => {
    list.replaceChildren(...items.map((value, i) => {
      const input = h('textarea', {
        class: 'input item-input', rows: '1',
        placeholder: `${placeholder} ${i + 1}`,
        'aria-label': `${label} ${i + 1}`,
      }) as HTMLTextAreaElement;
      input.value = value;
      const grow = () => {
        input.style.height = 'auto';
        input.style.height = `${input.scrollHeight}px`;
      };
      input.addEventListener('input', () => {
        items[i] = input.value; // the array is the source of truth on save
        grow();
      });
      input.addEventListener('keydown', (ev) => {
        if (ev.key === 'Enter') {
          ev.preventDefault(); // new item, not a form submit
          items.splice(i + 1, 0, '');
          sync(input);
        }
      });
      input.addEventListener('paste', (ev) => {
        const text = ev.clipboardData?.getData('text') ?? '';
        if (!text.includes('\n')) return;
        ev.preventDefault();
        const pasted = text.split('\n').map((l) => l.trim()).filter(Boolean);
        items.splice(i, 1, ...pasted);
        sync();
      });
      const move = (delta: -1 | 1) => {
        const target = i + delta;
        if (target < 0 || target >= items.length) return;
        [items[i], items[target]] = [items[target], items[i]];
        sync();
      };
      const up = h('button', {
        class: 'icon-btn item-move', type: 'button', title: 'Move up',
        'aria-label': `Move ${label} ${i + 1} up`,
        disabled: i === 0 ? 'disabled' : undefined,
        onClick: () => move(-1),
      }, icon('chevronUp'));
      const down = h('button', {
        class: 'icon-btn item-move', type: 'button', title: 'Move down',
        'aria-label': `Move ${label} ${i + 1} down`,
        disabled: i === items.length - 1 ? 'disabled' : undefined,
        onClick: () => move(1),
      }, icon('chevronDown'));
      const remove = h('button', {
        class: 'icon-btn item-remove', type: 'button', title: 'Remove',
        'aria-label': `Remove ${label} ${i + 1}`,
        onClick: () => {
          items.splice(i, 1);
          sync();
        },
      }, icon('close'));
      const row = h('div', { class: 'item-row' }, input, up, down, remove);
      requestAnimationFrame(grow); // size after the row is in the DOM
      return row;
    }));
    if (focus != null) {
      const rows = [...list.querySelectorAll<HTMLTextAreaElement>('.item-row textarea')];
      rows[Math.min(items.length, rows.length - 1)]?.focus();
    }
  };
  const add = h('button', { class: 'btn soft item-add', type: 'button' }, icon('plus'),
    `Add ${label.toLowerCase()}`);
  add.addEventListener('click', () => {
    items.push('');
    sync();
    const rows = [...list.querySelectorAll<HTMLTextAreaElement>('.item-row textarea')];
    rows[rows.length - 1]?.focus();
  });
  sync();
  return {
    box: h('div', { class: 'field' },
      h('label', null, label), list, add),
    values: () => items.map((item) => item.trim()).filter(Boolean),
  };
}

// Nutrition editor: a dropdown row per nutrient (the fixed set plus any
// scraped extras) with its value input; unset values sit at 0 and are not
// saved.
function nutriEditor(initial: NutritionRow[]): { box: HTMLElement; values: () => NutritionRow[] } {
  // Legacy labels ("Fats", "carbohydrates") fold onto the canonical rows, so
  // a nutrient never edits twice; saving writes the canonical labels back.
  const value = new Map<string, string>();
  for (const row of initial) {
    const target = canonicalNutrient(row.label) ?? row.label;
    if (row.value && !value.has(target)) {
      value.set(target, row.value);
    }
  }
  const labels: string[] = [...NUTRIENTS];
  for (const row of initial) {
    const target = canonicalNutrient(row.label) ?? row.label;
    if (!labels.includes(target)) {
      labels.push(target); // extra nutrients keep an editable row
    }
  }
  const rows: { label: string; input: HTMLInputElement }[] = [];
  const grid = h('div', { class: 'nutri-editor' });
  for (const label of labels) {
    const input = h('input', {
      class: 'input', type: 'text', value: value.get(label) ?? '0',
      'aria-label': `${label} value`,
    }) as HTMLInputElement;
    rows.push({ label, input });
    grid.append(h('div', { class: 'nutri-edit-row' },
      h('span', { class: 'nutri-edit-label' }, label), input));
  }
  return {
    box: h('div', { class: 'field' },
      h('label', null, 'Nutrition'), grid),
    values: () => {
      const out: NutritionRow[] = [];
      for (const { label, input } of rows) {
        const value = input.value.trim();
        if (!value || value === '0') continue;
        if (!out.some((row) => row.label === label)) {
          out.push({ label, value });
        }
      }
      return out;
    },
  };
}

// Full-page recipe editor, shared by create (#/s/:space/r/new) and edit
// (#/s/:space/r/:recipe/edit). Pictures are added from the device or with a
// link; the first one is the thumbnail.
export async function recipeEditView(main: HTMLElement, spaceId: string, recipeId: string | null): Promise<void> {
  const body = h('div', { class: 'recipes recipe-editor-page' });
  let imageUrls: string[] = [];
  let titleValue = '';

  async function render(): Promise<void> {
    const [books, tagList] = await Promise.all([
      api.listRecipeBooks(spaceId),
      api.listRecipeTags(spaceId),
    ]);
    const datalist = h('datalist', { id: 'recipe-tags-list' },
      ...tagList.map((t) => h('option', { value: t.tag })));
    const r = recipeId != null ? await api.getRecipe(spaceId, recipeId) : null;
    titleValue = r?.title ?? titleValue;
    imageUrls = r ? [...r.image_urls] : imageUrls;
    const picked = new Set(r?.book_ids ?? []);

    const title = h('input', {
      type: 'text', placeholder: 'Pancakes', value: titleValue,
    }) as HTMLInputElement;
    const tags = h('input', {
      type: 'text', placeholder: 'breakfast, quick', value: r?.tags.join(', ') ?? '',
      list: 'recipe-tags-list',
    }) as HTMLInputElement;
    const servings = h('input', {
      type: 'text', placeholder: '4 servings', value: r?.servings ?? '',
    }) as HTMLInputElement;
    const prep = h('input', {
      type: 'number', min: '0', placeholder: '10',
      value: r?.prep_minutes != null ? String(r.prep_minutes) : '',
    }) as HTMLInputElement;
    const cook = h('input', {
      type: 'number', min: '0', placeholder: '20',
      value: r?.cook_minutes != null ? String(r.cook_minutes) : '',
    }) as HTMLInputElement;
    // Notes ride the board's rich text editor; legacy plain-text notes keep
    // their line breaks via notesToHtml. Sanitized on save by getBody().
    const description = createRichEditor(spaceId, 'Personal notes (not scraped)…');
    description.setBody(notesToHtml(r?.description ?? ''));
    const ingredients = itemsEditor('Ingredients', r?.ingredients ?? [], 'Ingredient');
    const steps = itemsEditor('Steps', r?.steps ?? [], 'Step');
    const sourceUrl = h('input', {
      type: 'url', placeholder: 'https://… (where it came from)', value: r?.source_url ?? '',
    }) as HTMLInputElement;
    // Nutrition: one dropdown row per nutrient, values defaulting to 0.
    const nutrition = nutriEditor(r?.nutrition ?? []);

    // Picture manager: thumbnails with remove + make-thumbnail; pictures are
    // appended from the device or with a link.
    const thumbs = h('div', { class: 'recipe-pics' });
    const syncThumbs = () => {
      thumbs.replaceChildren(...imageUrls.map((url, i) => {
        const remove = h('button', {
          class: 'recipe-pic-del', 'aria-label': 'Remove picture', title: 'Remove picture',
          onClick: () => {
            imageUrls.splice(i, 1);
            syncThumbs();
          },
        }, icon('close'));
        const front = h('button', {
          class: 'recipe-pic-front', 'aria-label': 'Make thumbnail',
          title: 'Make this the thumbnail (first picture)',
          onClick: () => {
            const [moved] = imageUrls.splice(i, 1);
            imageUrls.unshift(moved);
            syncThumbs();
          },
        }, icon('chevronLeft'));
        const cell = h('div', { class: 'recipe-pic' },
          h('img', { src: recipeThumbSrc(url, 256), alt: `Picture ${i + 1}` }),
          i === 0 ? h('span', { class: 'recipe-pic-badge' }, 'Thumbnail') : null,
          front, remove);
        if (i === 0) front.style.display = 'none';
        return cell;
      }));
    };
    syncThumbs();

    const fileInput = h('input', {
      type: 'file', accept: 'image/jpeg,image/png,image/webp,image/gif,image/avif',
      class: 'hidden',
    }) as HTMLInputElement;
    const uploadBtn = h('button', { class: 'btn soft', type: 'button' }, icon('upload'), 'Add pictures');
    const link = h('input', {
      type: 'url', placeholder: '…or paste an image link (https://…)',
    }) as HTMLInputElement;
    const addLink = h('button', { class: 'btn soft', type: 'button' }, icon('plus'), 'Add link');
    uploadBtn.addEventListener('click', () => fileInput.click());
    fileInput.addEventListener('change', async () => {
      const files = [...(fileInput.files ?? [])];
      if (files.length === 0) return;
      uploadBtn.setAttribute('disabled', 'true');
      try {
        for (const file of files) {
          if (imageUrls.length >= 8) {
            toast('At most 8 pictures per recipe', 'error');
            break;
          }
          imageUrls.push(await api.uploadRecipeImage(spaceId, file));
        }
        syncThumbs();
        toast('Pictures added', 'success');
      } catch (err) {
        toast((err as Error).message, 'error');
      } finally {
        uploadBtn.removeAttribute('disabled');
        fileInput.value = '';
      }
    });
    const addFromLink = async () => {
      const value = link.value.trim();
      if (!value) return;
      if (imageUrls.length >= 8) {
        toast('At most 8 pictures per recipe', 'error');
        return;
      }
      // A stored-recipe URL can be re-pasted to share a picture between
      // recipes; anything else must be a remote http(s) link to download.
      const internal = value.startsWith(`/api/v1/spaces/${spaceId}/recipe-images/`);
      if (!internal && !/^https?:\/\/\S+$/i.test(value)) {
        toast('Paste an http(s) image link', 'error');
        return;
      }
      if (imageUrls.includes(value)) {
        toast('That picture is already on the recipe', 'error');
        return;
      }
      addLink.setAttribute('disabled', 'true');
      try {
        // The server downloads through its public-host guard and stores the
        // bytes like an upload; the paste never becomes a hotlink.
        const stored = internal ? value : await api.fetchRecipeImage(spaceId, value);
        if (imageUrls.includes(stored)) {
          toast('That picture is already on the recipe', 'error');
          return;
        }
        imageUrls.push(stored);
        link.value = '';
        syncThumbs();
        toast('Picture added', 'success');
      } catch (err) {
        toast((err as Error).message, 'error');
      } finally {
        addLink.removeAttribute('disabled');
      }
    };
    addLink.addEventListener('click', () => void addFromLink());
    link.addEventListener('keydown', (ev) => {
      if (ev.key === 'Enter') {
        ev.preventDefault(); // add the link, don't submit the whole form
        void addFromLink();
      }
    });

    const errorBox = h('div', { class: 'form-error' });
    // Lives in the page head, outside the <form>: the form attribute ties it
    // back so it still submits.
    const save = h('button', { class: 'btn primary', type: 'submit', form: 'recipe-form' },
      recipeId == null ? 'Add recipe' : 'Save changes');
    const form = h('form', {
      id: 'recipe-form',
      onSubmit: async (event: Event) => {
        event.preventDefault();
        if (!title.value.trim()) {
          errorBox.textContent = 'Please enter a title.';
          return;
        }
        const payload = {
          title: title.value.trim(),
          book_ids: [...picked],
          description: description.getBody(),
          ingredients: ingredients.values(),
          steps: steps.values(),
          tags: tags.value.split(',').map((t) => t.trim().toLowerCase()).filter(Boolean),
          servings: servings.value.trim(),
          prep_minutes: prep.value ? Number(prep.value) : null,
          cook_minutes: cook.value ? Number(cook.value) : null,
          image_urls: imageUrls,
          nutrition: nutrition.values(),
          source_url: sourceUrl.value.trim(),
        };
        save.setAttribute('disabled', 'true');
        try {
          const saved = recipeId == null
            ? await api.createRecipe(spaceId, payload)
            : await api.updateRecipe(spaceId, recipeId, payload);
          toast(recipeId == null ? 'Recipe added' : 'Recipe saved', 'success');
          go(`#/s/${spaceId}/r/${saved.id}`);
        } catch (err) {
          errorBox.textContent = (err as Error).message;
          save.removeAttribute('disabled');
        }
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Title'), title),
      h('div', { class: 'field' }, h('label', null, 'Books'), booksPicker(books, picked)),
      h('div', { class: 'grid-2' },
        h('div', { class: 'field' }, h('label', null, 'Tags (comma-separated)'), tags),
        h('div', { class: 'field' }, h('label', null, 'Servings'), servings)),
      h('div', { class: 'grid-2' },
        h('div', { class: 'field' }, h('label', null, 'Prep (min)'), prep),
        h('div', { class: 'field' }, h('label', null, 'Cook (min)'), cook)),
      h('div', { class: 'field' }, h('label', null, 'Pictures — first one is the thumbnail'),
        thumbs,
        h('div', { class: 'recipe-img-actions' }, uploadBtn, fileInput),
        h('div', { class: 'recipe-link-row' }, link, addLink)),
      h('div', { class: 'grid-2 item-cols' },
        ingredients.box,
        steps.box),
      nutrition.box,
      h('div', { class: 'field' }, h('label', null, 'Source URL'), sourceUrl),
      h('div', { class: 'field' }, h('label', null, 'Notes'), description.el),
      errorBox);

    const back = h('button', { class: 'btn ghost' }, icon('chevronLeft'),
      recipeId == null ? 'Recipes' : (titleValue || 'Recipe'));
    back.addEventListener('click', () =>
      go(recipeId == null ? `#/s/${spaceId}` : `#/s/${spaceId}/r/${recipeId}`));

    body.replaceChildren(
      h('div', { class: 'page-head' },
        back,
        h('h1', { class: 'page-title' }, recipeId == null ? 'New recipe' : `Edit “${titleValue}”`),
        h('span', { class: 'spacer' }),
        save),
      h('div', { class: 'card recipe-editor' }, datalist, form));
    title.focus();
  }

  try {
    await render();
  } catch (err) {
    clear(main);
    main.append(h('div', { class: 'empty-state' }, icon('photo'),
      h('strong', null, 'Recipe not found'),
      h('span', { class: 'drop-hint' }, (err as Error).message)));
    return;
  }
  clear(main);
  main.append(body);
}
