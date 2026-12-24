<script lang="ts">
  import '$lib/theme.css';
  import Sidebar from '$lib/components/Sidebar.svelte';

  let { children } = $props();
</script>

<div class="shell">
  <Sidebar />
  <main>{@render children()}</main>
</div>

<style>
  .shell {
    display: grid;
    grid-template-columns: 15rem minmax(0, 1fr);
    min-height: 100vh;
  }
  main {
    padding: 1.5rem 2rem;
    max-width: 72rem;
  }
  @media (max-width: 800px) {
    .shell {
      grid-template-columns: minmax(0, 1fr);
      align-content: start;
    }
    main {
      padding: 1rem;
    }
  }
</style>
