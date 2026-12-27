export type JsonObject = Record<string, unknown>;

export interface Wallet {
  balance_micros: number | null;
  currency: string;
}

export interface ApiKey {
  id: string;
  label: string;
  prefix: string;
  status: string;
  created_at: string;
  last_used_at?: string | null;
}

export interface LedgerEntry {
  id: string;
  created_at: string;
  type: string;
  amount_micros: number;
  balance_after_micros: number;
  currency: string;
  request_id?: string | null;
  idempotency_key: string;
  metadata?: unknown;
}

export interface BillingRecord {
  id: string;
  created_at: string;
  request_id: string;
  amount_micros: number;
  currency: string;
  status: string;
  metadata?: unknown;
  price_version_id?: string | null;
}

export interface UsageRecord {
  id: string;
  created_at: string;
  request_id: string;
  usage_source: string;
  prompt_tokens: number;
  completion_tokens: number;
  total_tokens: number;
  cache_read_tokens?: number;
  cache_write_tokens?: number;
  reasoning_tokens?: number;
  price_version_id?: string | null;
}

export interface RequestRecord {
  id: string;
  created_at: string;
  user_id: string;
  credential_id?: string;
  session_id?: string | null;
  model: string;
  protocol: string;
  upstream_protocol?: string | null;
  status: string;
  client_status_code?: number | null;
  finish_reason?: string | null;
  committed?: boolean;
  is_stream?: boolean;
  trace_id?: string;
  route_policy_id?: string | null;
  price_version_id?: string | null;
  provider_template_id?: string | null;
  provider_account_id?: string | null;
  provider_key_id?: string | null;
  error_category?: string | null;
  error_message?: string | null;
  started_at?: string | null;
  finished_at?: string | null;
}

export interface AttemptRecord {
  id: string;
  attempt_no: number;
  status: string;
  provider_account_id?: string | null;
  provider_key_id?: string | null;
  model: string;
  upstream_protocol?: string | null;
  http_status?: number | null;
  error_category?: string | null;
  error_message?: string | null;
  committed?: boolean;
  started_at?: string | null;
}

export interface RequestDetail {
  request: RequestRecord;
  attempts?: AttemptRecord[];
  usage?: UsageRecord | null;
  billing?: BillingRecord | null;
}

export interface SessionRecord {
  id: string;
  user_id: string;
  username?: string | null;
  protocol: string;
  model: string;
  title?: string | null;
  status: string;
  updated_at: string;
  created_at: string;
  expires_at: string;
}

export interface SessionMessage {
  id: string;
  seq: number;
  role: string;
  source: string;
  active: boolean;
  content: unknown;
  created_at: string;
}

export interface SessionDetail {
  session: SessionRecord;
  messages?: SessionMessage[];
  compaction_cache?: {
    replaced_count: number;
    prefix_hash: string;
    level: string;
    created_at: string;
    updated_at: string;
    expires_at: string;
  };
}

export type ProviderDefaults = Pick<ProviderTemplate, "timeouts" | "retry" | "compaction">;

export interface ProviderTemplateList {
  templates: ProviderTemplate[];
  defaults?: ProviderDefaults;
}

export interface ProviderTemplate {
  id: string;
  name: string;
  protocol?: string;
  base_url?: string;
  auth_style?: string;
  capabilities?: JsonObject;
  nonsecret_headers?: JsonObject;
  headers?: JsonObject;
  timeouts?: JsonObject;
  retry?: JsonObject;
  compaction?: JsonObject;
  config_version?: number;
}

export interface ProviderKey {
  id: string;
  name: string;
  prefix: string;
  status: string;
  weight: number;
  protocols?: string[];
  models?: string[];
  auth_style?: string | null;
  config?: JsonObject;
  configured_task_credentials?: Record<string, string[]>;
  task_credential_bindings?: Record<string, Record<string, string>>;
  protocol_health?: Record<string, string>;
  consecutive_failures: number;
  cooldown_until?: string | null;
  last_used_at?: string | null;
  last_error?: string | null;
}

export interface ProviderAccount {
  id: string;
  template_id: string;
  template_ids?: string[];
  template_name?: string;
  template_names?: string[];
  name: string;
  endpoint?: string | null;
  base_urls?: string[];
  models?: string[];
  model_mapping?: JsonObject;
  task_config?: JsonObject;
  config?: JsonObject;
  priority?: number;
  weight: number;
  status: string;
  balance_micros?: number | null;
  balance_currency?: string;
  last_checkin_at?: string | null;
  nonsecret_config?: JsonObject;
  template?: ProviderTemplate | null;
  templates?: ProviderTemplate[];
  keys?: ProviderKey[];
}

export interface RoutingPolicy {
  id: string;
  name: string;
  scope: string;
  user_id?: string | null;
  model_pattern?: string;
  strategy: string;
  max_attempts: number;
  config?: JsonObject;
  enabled: boolean;
  updated_at: string;
}

export interface PriceVersion {
  id: string;
  model_pattern: string;
  effective_crons?: string[];
  input_per_million_micros: number;
  output_per_million_micros: number;
  cache_read_per_million_micros: number;
  cache_write_per_million_micros: number;
}

export interface AuditEvent {
  id: string;
  created_at: string;
  actor_type: string;
  actor_id?: string | null;
  action: string;
  object_type: string;
  object_id: string;
  config_version?: number | null;
  detail?: unknown;
}

export interface ConfigVersion {
  id: string;
  config_version: number;
  created_at: string;
  actor_id: string;
  note?: string | null;
  snapshot?: unknown;
}

export interface PluginInfo {
  id: string;
  display_name?: string;
  version: string;
  path: string;
  kind: string;
  status: string;
  fail_policy: string;
  hooks_registered?: string[];
  circuit?: { open?: boolean; reason?: string } | null;
  hook_calls: number;
  hook_errors: number;
  slow_calls: number;
  installed?: boolean;
  enabled?: boolean;
}

export interface PluginTask {
  id: string;
  task_type: string;
  status: string;
  attempts: number;
  max_attempts: number;
  last_error?: string | null;
  scheduled_at?: string | null;
  completed_at?: string | null;
}

export interface StatsSummary {
  requests: number;
  succeeded: number;
  failed: number;
  cancelled: number;
  partial: number;
  total_tokens: number;
  prompt_tokens: number;
  completion_tokens: number;
  revenue_micros: number;
}

export interface StatsBucket {
  start: string;
  succeeded: number;
  failed: number;
  cancelled: number;
  partial: number;
  prompt_tokens: number;
  completion_tokens: number;
  revenue_micros: number;
}

export interface DashboardProviderKey {
  id: string;
  name?: string | null;
  prefix?: string | null;
  account_id?: string | null;
  account_name?: string | null;
  account?: string | null;
  status?: string | null;
  health?: string | null;
  success?: number;
  succeeded?: number;
  failed?: number;
  requests?: number;
  total_requests?: number;
  balance_micros?: number | null;
  balance_currency?: string | null;
  last_balance_at?: string | null;
  last_checkin_at?: string | null;
  checkin_status?: string | null;
  cooldown_until?: string | null;
  consecutive_failures?: number;
  last_error?: string | null;
  error?: string | null;
  buckets?: StatsBucket[];
  history?: StatsBucket[];
  totals?: {
    requests?: number;
    succeeded?: number;
    failed?: number;
  } | null;
  tasks?: {
    checkin?: { status?: string | null; result?: unknown } | null;
    balance?: { status?: string | null; result?: unknown } | null;
  } | null;
}

export interface DashboardUserData {
  id?: string;
  username?: string;
  role?: string;
  status?: string;
  wallet?: Wallet | null;
  api_keys?: ApiKey[];
  summary?: StatsSummary | null;
}

export interface DashboardCounts {
  users?: number;
  active_users?: number;
  provider_accounts?: number;
  active_provider_accounts?: number;
  provider_keys?: number;
  active_provider_keys?: number;
  healthy_provider_keys?: number;
  total_wallet_balance_micros?: number;
}

export interface DashboardOverview {
  scope: "admin" | "user" | string;
  summary?: StatsSummary | null;
  buckets?: StatsBucket[];
  user?: DashboardUserData | null;
  counts?: DashboardCounts | null;
  provider_keys?: DashboardProviderKey[];
  generated_at?: string | null;
}

export interface UserDetail {
  user: UserDetailUser;
  wallet?: Wallet | null;
  api_keys?: ApiKey[];
  quota?: QuotaPolicy | null;
}

export interface UserDetailUser {
  [key: string]: unknown;
  id: string;
  username: string;
  role: string;
  status: string;
  invite_expires_at?: string | null;
  created_at: string;
  wallet?: Wallet | null;
}

export interface QuotaPolicy {
  max_concurrent: number;
  max_requests_per_minute: number;
}
