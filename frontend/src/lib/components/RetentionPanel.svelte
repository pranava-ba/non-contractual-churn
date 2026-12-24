<script lang="ts">
  import { goto } from '$app/navigation';
  import { api, ApiError } from '$lib/api';
  import type { JobInfo } from '$lib/types';

  let { job }: { job: JobInfo } = $props();

  let confirming = $state(false);
  let deleting = $state(false);
  let error = $state('');

  const day = (iso: string) =>
    new Date(iso).toLocaleDateString(undefined, { year: 'numeric', month: 'short', day: 'numeric' });

  // null: an API that does not send the retention fields gets no line at all.
  const line = $derived.by(() => {
    if (job.retention_mode === undefined) return null;
    if (job.files_deleted_at) {
      return job.retention_mode === 'delete'
        ? 'Your uploaded file was deleted right after processing.'
        : 'Your uploaded file was deleted.';
    }
    if (job.files_expire_at) return `Your uploaded file will be deleted on ${day(job.files_expire_at)}.`;
    return null;
  });

  async function remove() {
    deleting = true;
    error = '';
    try {
      await api.deleteJob(job.id);
      await goto('/');
    } catch (e) {
      error = e instanceof ApiError ? e.message : 'Could not delete the job';
      confirming = false;
    } finally {
      deleting = false;
    }
  }
</script>

<div class="retention">
  {#if line}<p data-testid="retention-info">{line}</p>{/if}
  {#if confirming}
    <p class="warn">This permanently deletes the forecast results and any stored files for this job.</p>
    <button type="button" class="danger" onclick={remove} disabled={deleting}>
      {deleting ? 'Deleting…' : 'Yes, delete'}
    </button>
    <button type="button" class="plain" onclick={() => (confirming = false)} disabled={deleting}>Cancel</button>
  {:else}
    <button type="button" class="plain" onclick={() => (confirming = true)}>Delete this job's data</button>
  {/if}
  {#if error}<p class="errors" role="alert">{error}</p>{/if}
</div>

<style>
  .retention {
    margin: 0.75rem 0;
  }
  .warn {
    color: var(--warn);
  }
  .errors {
    color: var(--bad);
  }
  button {
    border-radius: var(--radius);
    padding: 0.35rem 0.8rem;
    cursor: pointer;
    margin-right: 0.5rem;
  }
  .plain {
    background: transparent;
    color: inherit;
    border: 1px solid var(--muted);
  }
  .danger {
    background: var(--bad);
    color: var(--on-accent);
    border: 0;
  }
  button:disabled {
    opacity: 0.6;
    cursor: wait;
  }
</style>
