// Recipe book view for recipe spaces: cards with tags, book collections,
// search, a create dialog, and scraping recipes straight from popular sites.

import { api, type Recipe, type RecipeBook } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { confirmDialog, promptDialog } from './dialog';
import { toast } from './toast';

const mins = (n: number | null): string | null =>
  n == null ? null : `${n} min`;

function recipeMeta(r: Recipe): string {
  return [mins(r.prep_minutes), mins(r.cook_minutes), r.servings || null]
    .filter(Boolean)
    .join(' · ');
}

function lines(value: string): string[] {
  return value.split('\n').map((l) => l.trim()).filter(Boolean);
}

interface RecipeFormInput {
  title: string;
  book_id?: string;
  description: string;
  ingredients: string[];
  steps: string[];
  tags: string[];
  servings: string;
  prep: string;
  cook: string;
}

function newRecipeDialog(books: RecipeBook[]): Promise<RecipeFormInput | null> {
  return new Promise((resolve) => {
    const title = h('input', { type: 'text', placeholder: 'Pancakes' }) as HTMLInputElement;
    const book = h('select', null,
      h('option', { value: '' }, books.length > 0 ? '— no book —' : '— no books yet —'),
      ...books.map((b) => h('option', { value: b.id }, b.name)),
    ) as HTMLSelectElement;
    const tags = h('input', {
      type: 'text', placeholder: 'breakfast, quick',
    }) as HTMLInputElement;
    const servings = h('input', { type: 'text', placeholder: '4 servings' }) as HTMLInputElement;
    const prep = h('input', { type: 'number', min: '0', placeholder: '10' }) as HTMLInputElement;
    const cook = h('input', { type: 'number', min: '0', placeholder: '20' }) as HTMLInputElement;
    const description = h('textarea', { rows: '2', placeholder: 'A short note…' }) as HTMLTextAreaElement;
    const ingredients = h('textarea', {
      rows: '6', placeholder: 'One ingredient per line',
    }) as HTMLTextAreaElement;
    const steps = h('textarea', {
      rows: '6', placeholder: 'One step per line',
    }) as HTMLTextAreaElement;
    const errorBox = h('div', { class: 'form-error' });
    const done = (value: RecipeFormInput | null) => {
      backdrop.remove();
      resolve(value);
    };
    const backdrop = h('div', { class: 'modal-backdrop' });
    const form = h('form', {
      onSubmit: (event: Event) => {
        event.preventDefault();
        if (!title.value.trim()) {
          errorBox.textContent = 'Please enter a title.';
          return;
        }
        done({
          title: title.value.trim(),
          book_id: book.value || undefined,
          description: description.value.trim(),
          ingredients: lines(ingredients.value),
          steps: lines(steps.value),
          tags: tags.value.split(',').map((t) => t.trim().toLowerCase()).filter(Boolean),
          servings: servings.value.trim(),
          prep: prep.value,
          cook: cook.value,
        });
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Title'), title),
      h('div', { class: 'grid-2' },
        h('div', { class: 'field' }, h('label', null, 'Book'), book),
        h('div', { class: 'field' }, h('label', null, 'Tags (comma-separated)'), tags)),
      h('div', { class: 'grid-3' },
        h('div', { class: 'field' }, h('label', null, 'Servings'), servings),
        h('div', { class: 'field' }, h('label', null, 'Prep (min)'), prep),
        h('div', { class: 'field' }, h('label', null, 'Cook (min)'), cook)),
      h('div', { class: 'field' }, h('label', null, 'Description'), description),
      h('div', { class: 'grid-2' },
        h('div', { class: 'field' }, h('label', null, 'Ingredients'), ingredients),
        h('div', { class: 'field' }, h('label', null, 'Steps'), steps)),
      errorBox,
      h('div', { class: 'row-between' },
        h('button', { class: 'btn ghost', type: 'button', onClick: () => done(null) }, 'Cancel'),
        h('button', { class: 'btn primary', type: 'submit' }, 'Add recipe')));
    backdrop.append(h('div', { class: 'modal recipe-modal' },
      h('div', { class: 'modal-head' }, h('h2', null, 'New recipe')), form));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) done(null);
    });
    document.body.append(backdrop);
    title.focus();
  });
}

function scrapeDialog(books: RecipeBook[]): Promise<{ url: string; book_id?: string } | null> {
  return new Promise((resolve) => {
    const url = h('input', {
      type: 'url', placeholder: 'https://www.allrecipes.com/recipe/…',
    }) as HTMLInputElement;
    const book = h('select', null,
      h('option', { value: '' }, '— no book —'),
      ...books.map((b) => h('option', { value: b.id }, b.name)),
    ) as HTMLSelectElement;
    const errorBox = h('div', { class: 'form-error' });
    const submit = h('button', { class: 'btn primary', type: 'submit' }, 'Scrape');
    const done = (value: { url: string; book_id?: string } | null) => {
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
        done({ url: url.value.trim(), book_id: book.value || undefined });
      },
    },
      h('div', { class: 'field' }, h('label', null, 'Recipe URL'), url),
      h('div', { class: 'field' }, h('label', null, 'Save into book'), book),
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

function recipeDetail(r: Recipe, onDelete: () => void): void {
  const backdrop = h('div', { class: 'modal-backdrop' });
  const done = () => backdrop.remove();
  const meta = recipeMeta(r);
  backdrop.append(h('div', { class: 'modal recipe-detail' },
    h('div', { class: 'modal-head' },
      h('h2', null, r.title),
      h('span', { class: 'p-muted recipe-detail-meta' },
        [meta, `by ${r.author_email}`].filter(Boolean).join(' · ')),
      r.can_delete ? h('button', {
        class: 'icon-btn danger',
        title: 'Delete recipe',
        onClick: async () => {
          done();
          onDelete();
        },
      }, icon('trash')) : null),
    r.image_url ? h('img', { class: 'recipe-detail-img', src: r.image_url, alt: r.title }) : null,
    r.description ? h('p', { class: 'p-muted' }, r.description) : null,
    r.tags.length > 0
      ? h('div', { class: 'recipe-tags' },
        ...r.tags.map((t) => h('span', { class: 'p-badge' }, t)))
      : null,
    h('div', { class: 'recipe-detail-cols' },
      h('div', { class: 'recipe-detail-col' },
        h('h3', null, 'Ingredients'),
        h('ul', { class: 'recipe-ing' },
          ...r.ingredients.map((i) => h('li', null, i)))),
      h('div', { class: 'recipe-detail-col' },
        h('h3', null, 'Steps'),
        h('ol', { class: 'recipe-steps' },
          ...r.steps.map((s) => h('li', null, s))))),
    r.source_url
      ? h('a', { class: 'recipe-source', href: r.source_url, target: '_blank', rel: 'noopener noreferrer' },
        'View original recipe ↗')
      : null,
    h('div', { class: 'row-between' },
      h('button', { class: 'btn ghost', type: 'button', onClick: done }, 'Close'))));
  backdrop.addEventListener('click', (event) => {
    if (event.target === backdrop) done();
  });
  document.body.append(backdrop);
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

  const removeRecipe = async (r: Recipe) => {
    const ok = await confirmDialog('Delete recipe', `“${r.title}” will be deleted.`, 'Delete');
    if (!ok) return;
    try {
      await api.deleteRecipe(spaceId, r.id);
      toast('Recipe deleted', 'success');
      await refresh();
    } catch (err) {
      toast((err as Error).message, 'error');
    }
  };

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
        const ok = await promptDialog('Delete book',
          `Recipes in “${book.name}” become unfiled, nothing is deleted`);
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
    return chips;
  };

  const card = (r: Recipe) => {
    const meta = recipeMeta(r);
    return h('article', {
      class: 'card recipe-card',
      onClick: () => recipeDetail(r, () => void removeRecipe(r)),
    },
      r.image_url
        ? h('div', { class: 'recipe-card-img' },
          h('img', { src: r.image_url, alt: r.title, loading: 'lazy' }))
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
        const r = await api.scrapeRecipe(spaceId, picked.url, { book_id: picked.book_id });
        toast(`Scraped “${r.title}”`, 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });
    const create = h('button', { class: 'btn primary' }, icon('plus'), 'New recipe');
    create.addEventListener('click', async () => {
      const picked = await newRecipeDialog(books);
      if (!picked) return;
      try {
        await api.createRecipe(spaceId, {
          title: picked.title,
          book_id: picked.book_id,
          description: picked.description,
          ingredients: picked.ingredients,
          steps: picked.steps,
          tags: picked.tags,
          servings: picked.servings,
          prep_minutes: picked.prep ? Number(picked.prep) : null,
          cook_minutes: picked.cook ? Number(picked.cook) : null,
        });
        toast('Recipe added', 'success');
        await refresh();
      } catch (err) {
        toast((err as Error).message, 'error');
      }
    });

    const tagsRow = tagChips();
    body.replaceChildren(
      h('div', { class: 'recipe-head' },
        h('h1', { class: 'page-title' }, 'Recipes'),
        h('span', { class: 'spacer' }),
        h('div', { class: 'recipe-search' }, icon('search'), search),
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
