<script>
  import { onMount } from "svelte";
  import * as api from "$lib/api.js";
  import { Button } from "$lib/components/ui/button/index.js";
  import { Badge } from "$lib/components/ui/badge/index.js";
  import * as Tabs from "$lib/components/ui/tabs/index.js";
  import Titlebar from "./components/Titlebar.svelte";
  import Endpoint from "./components/Endpoint.svelte";
  import ServerList from "./components/ServerList.svelte";
  import Editor from "./components/Editor.svelte";
  import Marketplace from "./components/Marketplace.svelte";

  let status = $state({ running: false, endpoint: "" });
  let keys = $state([]);
  let servers = $state([]);
  let autostart = $state(false);
  let editorOpen = $state(false);
  let editing = $state(null);
  let tab = $state("configure");

  /**
   * Inputs: none. Outputs: refreshed status, API keys, servers, autostart.
   */
  async function refresh() {
    const [nextStatus, nextKeys, nextServers, nextAutostart] =
      await Promise.all([
        api.getStatus(),
        api.listKeys(),
        api.listServers(),
        api.getAutostart(),
      ]);
    status = nextStatus;
    keys = nextKeys;
    servers = nextServers;
    autostart = !!nextAutostart;
  }

  /**
   * Inputs: none. Outputs: toggled funnel running state.
   */
  async function onToggle() {
    try {
      const current = await api.getStatus();
      if (current.running) await api.stopFunnel();
      else await api.startFunnel();
      await refresh();
    } catch (e) {
      alert(String(e));
    }
  }

  /**
   * Inputs: optional server. Outputs: opened editor.
   */
  function onEdit(server) {
    editing = server;
    editorOpen = true;
  }

  /**
   * Inputs: none. Outputs: local docs server started and opened in the browser.
   */
  async function onDocs() {
    try {
      await api.openDocs();
    } catch (e) {
      alert(String(e));
    }
  }

  onMount(() => {
    // Pick up edits made elsewhere (e.g. `sumeru servers …`) when the window comes back.
    window.addEventListener("focus", () => refresh().catch(console.error));
    // Shows and clears `status.notice` (e.g. a keychain prompt) without a click.
    setInterval(() => api.getStatus().then((s) => (status = s)).catch(console.error), 5000);
    (async () => {
      // Up to 2 min: startup waits on the keychain (a prompt on first launch or after updates).
      for (let i = 0; i < 480; i++) {
        await refresh();
        if (status.running) break;
        await new Promise((r) => setTimeout(r, 250));
      }
    })().catch((e) => {
      console.error(e);
      alert(String(e));
    });
  });
</script>

<Titlebar />

<header class="flex items-center justify-between gap-4 max-sm:flex-col max-sm:items-start">
  <div>
    <h1 class="text-2xl tracking-tight font-semibold m-0">sumeru</h1>
    <p class="text-muted-foreground text-sm m-0">
      Configure here · funnel runs in the tray
    </p>
  </div>
  <div class="flex items-center gap-2 flex-wrap">
    <Badge variant={status.running ? "default" : "outline"}>
      {#if status.running}
        <span class="relative flex size-2" aria-hidden="true">
          <span
            class="absolute inset-0 animate-ping motion-reduce:animate-none rounded-full bg-current opacity-75"
          ></span>
          <span class="relative size-2 rounded-full bg-current"></span>
        </span>
      {/if}
      {status.running ? "running" : "stopped"}
    </Badge>
    <Button variant="ghost" onclick={onDocs}>Docs</Button>
    <Button variant="ghost" onclick={onToggle}>
      {status.running ? "Pause" : "Resume"}
    </Button>
  </div>
</header>

{#if status.notice}
  <p role="status" class="rounded-md border border-amber-500/50 bg-amber-500/10 px-3 py-2 text-sm m-0">
    {status.notice}
  </p>
{/if}

<Tabs.Root bind:value={tab}>
  <Tabs.List>
    <Tabs.Trigger value="configure">Configure</Tabs.Trigger>
    <Tabs.Trigger value="marketplace">Marketplace</Tabs.Trigger>
  </Tabs.List>
  <Tabs.Content value="configure" class="grid gap-4">
    <Endpoint {status} {keys} {servers} bind:autostart {refresh} />
    <ServerList {servers} {onEdit} {refresh} />
  </Tabs.Content>
  <Tabs.Content value="marketplace">
    <Marketplace {servers} {refresh} />
  </Tabs.Content>
</Tabs.Root>

<Editor bind:open={editorOpen} server={editing} onSaved={refresh} />
