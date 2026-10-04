<script lang="ts">
  import { tick } from 'svelte';

  let {
    open = $bindable(false),
    hideNext = $bindable(false),
    onsample
  }: {
    open?: boolean;
    /** The "Don't show this again" checkbox. The host persists it when the dialog closes. */
    hideNext?: boolean;
    /** Called by the last step's "Try the sample data" button. */
    onsample?: () => void;
  } = $props();

  const steps = [
    {
      title: 'Welcome',
      body: [
        'This tool looks at your customers’ purchase history and forecasts, for every customer, how likely they are to still be active, how many purchases to expect next, and what they are worth (customer lifetime value, CLV).',
        'This short tour takes about a minute. You can open it again any time with the Help button.'
      ]
    },
    {
      title: 'Prepare your file',
      body: [
        'Upload a CSV with one row per purchase and these columns:',
        'customer_id: any text or number that identifies the customer.',
        'transaction_date: when they bought, for example 2024-03-17.',
        'amount (optional): what they spent. Without it you get purchase forecasts but no CLV.',
        'The column names must match exactly. At least a few months of history gives the best results.'
      ]
    },
    {
      title: 'Choose your options',
      body: [
        'Precision: “Automatic” picks the fast estimator, or the slower high-precision one for small customer lists. You can ask for a high-precision refit from the results page later.',
        'CLV range: “Automatic” gives a calibrated range when your history is long enough to test the forecasts against what really happened.',
        'Data retention: keep your uploaded file for a number of days, or delete it as soon as the forecast is ready. Your results stay either way until you delete the job.'
      ]
    },
    {
      title: 'Read your results',
      body: [
        'P(alive) is the chance a customer is still active. Close to 1 means almost certainly yes; low means they have probably gone.',
        'Expected purchases and CLV are forecasts for the next 52 weeks. The CLV range shows how uncertain each one is.',
        'The calibration check tells you whether the forecasts matched reality on your earlier history. Flat bars are good.',
        'The customer table below the charts can be sorted, searched and exported to CSV.'
      ]
    },
    {
      title: 'Try it now',
      body: [
        'Not sure where to start? Load the sample dataset: 6,919 purchases from 2,357 CD-store customers over 18 months (the well-known CDNOW data). It takes a few seconds to forecast.',
        'Tick “Don’t show this again” below if you do not want this tour on start-up.'
      ]
    }
  ];

  let step = $state(0);
  let dialog = $state<HTMLElement | null>(null);
  const last = $derived(step === steps.length - 1);

  $effect(() => {
    if (open) {
      step = 0;
      void tick().then(() => dialog?.focus());
    }
  });

  function close() {
    open = false;
  }

  function onkeydown(e: KeyboardEvent) {
    if (e.key === 'Escape') {
      e.preventDefault();
      close();
    } else if (e.key === 'ArrowRight' && !last) {
      step++;
    } else if (e.key === 'ArrowLeft' && step > 0) {
      step--;
    }
  }

  function trySample() {
    close();
    onsample?.();
  }
</script>

{#if open}
  <!-- svelte-ignore a11y_no_static_element_interactions -->
  <div class="backdrop" data-testid="tutorial-backdrop" onkeydown={onkeydown}>
    <div
      class="dialog"
      role="dialog"
      aria-modal="true"
      aria-labelledby="tutorial-title"
      tabindex="-1"
      bind:this={dialog}
    >
      <p class="count" data-testid="tutorial-step">Step {step + 1} of {steps.length}</p>
      <h2 id="tutorial-title">{steps[step].title}</h2>
      {#each steps[step].body as para}<p>{para}</p>{/each}

      <label class="hide">
        <input type="checkbox" bind:checked={hideNext} /> Don’t show this again
      </label>

      <div class="actions">
        <button type="button" class="plain" onclick={close}>Close</button>
        <span class="spacer"></span>
        {#if step > 0}<button type="button" class="plain" onclick={() => step--}>Back</button>{/if}
        {#if last}
          {#if onsample}<button type="button" class="primary" onclick={trySample}>Try the sample data</button>{/if}
        {:else}
          <button type="button" class="primary" onclick={() => step++}>Next</button>
        {/if}
      </div>
    </div>
  </div>
{/if}

<style>
  .backdrop {
    position: fixed;
    inset: 0;
    background: rgba(15, 23, 42, 0.55);
    display: flex;
    align-items: center;
    justify-content: center;
    padding: 1rem;
    z-index: 100;
  }
  .dialog {
    background: var(--card);
    color: var(--fg);
    border-radius: 12px;
    max-width: 34rem;
    width: 100%;
    padding: 1.5rem;
    box-shadow: 0 20px 50px rgba(0, 0, 0, 0.3);
    outline: none;
  }
  h2 {
    margin: 0.1rem 0 0.75rem;
  }
  .count {
    margin: 0;
    color: var(--muted);
    font-size: 0.85rem;
  }
  .hide {
    display: block;
    margin: 1rem 0;
    color: var(--muted);
  }
  .actions {
    display: flex;
    gap: 0.5rem;
    align-items: center;
  }
  .spacer {
    flex: 1;
  }
  button {
    border-radius: 8px;
    padding: 0.45rem 1rem;
    font-size: 0.95rem;
    cursor: pointer;
  }
  .primary {
    background: var(--accent);
    color: #fff;
    border: 0;
  }
  .plain {
    background: transparent;
    color: inherit;
    border: 1px solid var(--line);
  }
</style>
