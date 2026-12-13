import { api, ApiError, setAuth } from '../api';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { emit, state } from '../state';
import { toast } from './toast';

// Eye button inside a password box: reveal until clicked back. Separate
// helper because the sign-up form needs it on the repeat field too.
function eyeToggle(input: HTMLInputElement): HTMLElement {
  const toggle = h('button', {
    type: 'button',
    class: 'input-eye',
    title: 'Show password',
    'aria-label': 'Show password',
  }, icon('eye'));
  toggle.addEventListener('click', () => {
    const show = input.type === 'password';
    input.type = show ? 'text' : 'password';
    toggle.replaceChildren(icon(show ? 'eyeOff' : 'eye'));
    const label = show ? 'Hide password' : 'Show password';
    toggle.title = label;
    toggle.setAttribute('aria-label', label);
  });
  return h('div', { class: 'input-eye-wrap' }, input, toggle);
}

export function authView(root: HTMLElement): void {
  let mode: 'login' | 'register' = 'login';
  const errorBox = h('div', { class: 'form-error' });
  const username = h('input', {
    type: 'text', autocomplete: 'username', placeholder: 'cory',
  });
  const email = h('input', {
    type: 'email', autocomplete: 'email', placeholder: 'you@example.com (optional)',
  });
  const password = h('input', {
    type: 'password', autocomplete: 'current-password', placeholder: '••••••••',
  });
  const confirm = h('input', {
    type: 'password', autocomplete: 'new-password', placeholder: '••••••••',
  });
  const emailField = h('div', { class: 'field hidden' }, h('label', null, 'Email'), email);
  const confirmField = h('div', { class: 'field hidden' },
    h('label', null, 'Repeat password'), eyeToggle(confirm));
  const submit = h('button', { class: 'btn', type: 'submit' }, 'Sign in');

  const tabLogin = h('button', {
    class: 'auth-tab active',
    type: 'button',
    onClick: () => switchMode('login'),
  }, 'Sign in');
  const tabRegister = h('button', {
    class: 'auth-tab',
    type: 'button',
    onClick: () => switchMode('register'),
  }, 'Create account');

  function switchMode(next: 'login' | 'register'): void {
    mode = next;
    tabLogin.classList.toggle('active', mode === 'login');
    tabRegister.classList.toggle('active', mode === 'register');
    clear(errorBox);
    emailField.classList.toggle('hidden', mode === 'login');
    confirmField.classList.toggle('hidden', mode === 'login');
    submit.textContent = mode === 'login' ? 'Sign in' : 'Create account';
  }

  const form = h(
    'form',
    {
      onSubmit: async (event: Event) => {
        event.preventDefault();
        errorBox.textContent = '';
        submit.setAttribute('disabled', 'true');
        try {
          if (mode === 'login') {
            const { token, user } = await api.login(
              (username as HTMLInputElement).value.trim(),
              (password as HTMLInputElement).value,
            );
            setAuth(token, user);
            state.user = await api.me();
          } else {
            if (password.value !== confirm.value) {
              errorBox.textContent = 'Passwords do not match';
              return;
            }
            const created = await api.register(
              (username as HTMLInputElement).value.trim(),
              (email as HTMLInputElement).value.trim(),
              (password as HTMLInputElement).value,
            );
            if (created.approved === false) {
              toast('Account created — waiting for admin approval before you can sign in.', 'success');
              switchMode('login');
              return;
            }
            const { token, user } = await api.login(
              (username as HTMLInputElement).value.trim(),
              (password as HTMLInputElement).value,
            );
            setAuth(token, user);
            state.user = await api.me();
            toast('Welcome to Ether', 'success');
          }
          emit('auth-ok');
        } catch (err) {
          errorBox.textContent =
            err instanceof ApiError ? err.detail || err.title : 'Network error';
        } finally {
          submit.removeAttribute('disabled');
        }
      },
    },
    h('div', { class: 'field' }, h('label', null, 'Username'), username),
    emailField,
    h('div', { class: 'field' }, h('label', null, 'Password'), eyeToggle(password)),
    confirmField,
    errorBox,
    submit,
  );

  clear(root);
  root.append(
    h(
      'div',
      { class: 'auth-wrap' },
      h(
        'div',
        { class: 'auth-card' },
        h('div', { class: 'auth-logo' }, icon('ether'), h('span', null, 'eth', h('em', null, 'er'))),
        h('p', { class: 'auth-sub' }, 'Self-hosted file sync & share'),
        h('div', { class: 'auth-tabs' }, tabLogin, tabRegister),
        form,
      ),
    ),
  );
  (username as HTMLInputElement).focus();
}
