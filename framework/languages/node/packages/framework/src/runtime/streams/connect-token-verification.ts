import { AsyncLocalStorage } from 'node:async_hooks';
import { createHash } from 'node:crypto';
import { logs, SeverityNumber } from '@opentelemetry/api-logs';
import {
  ZLinkFrameworkErrorKind,
  ZLinkFrameworkException,
  type ZLinkConnectTokenClaims,
  type ZLinkConnectTokens,
  type ZLinkConnectTokenVerificationOptions
} from '../../contracts';
import { METRIC_NAMES, type ZLinkRuntimeMetrics } from '../diagnostics/runtime-metrics';
import { TELEMETRY_INSTRUMENTATION_NAME } from '../diagnostics/message-flow-record';
import { ConnectTokenOpener } from './connect-token-opener';

type Rejected = 'invalid_or_expired' | 'wrong_client' | 'wrong_server' | 'spent';
interface Reservation {
  readonly hash: string;
  readonly expiresAt: bigint;
}
interface Authentication {
  reservation?: Reservation;
  outcome: 'unbound' | 'bound' | 'failed';
}

const authenticationScope = new AsyncLocalStorage<Authentication>();
const logger = logs.getLogger(TELEMETRY_INSTRUMENTATION_NAME);
const millisecondsPerSecond = 1000n;
// Only the nonce (24 bytes) and sealed private data (1024 bytes) are authenticated by the AEAD.
// The public bytes around them (timestamps, timeout, address copies, padding) are not, so the
// consumption key covers token[37..1085) alone.
const consumptionKeyStart = 37;
const consumptionKeyEnd = 1085;

export class ConnectTokenVerification {
  private readonly opener: ConnectTokenOpener;
  private readonly spotAddress: string;
  // The seal fixes the expiry for a token. Bucketing by expiry bounds pruning
  // to the accepted lifetime window and stores each reservation once.
  private readonly tokens = new Map<bigint, Map<string, Reservation>>();

  constructor(
    options: ZLinkConnectTokenVerificationOptions,
    private readonly startedAt: number,
    private readonly nodeName: string,
    private readonly metrics?: ZLinkRuntimeMetrics
  ) {
    this.opener = new ConnectTokenOpener(options.protocolId!, options.key!, options.previousKey);
    this.spotAddress = options.spotAddress!;
  }

  reserve(
    token: Uint8Array,
    clientId: bigint
  ): Rejected | { reservation: Reservation; claims: ZLinkConnectTokenClaims } {
    if (!(token instanceof Uint8Array) || token.length !== 2048) return 'invalid_or_expired';
    // Use one snapshot for the native call and the digest, including for a shared input buffer.
    const bytes = Buffer.from(token);
    try {
      const opened = this.opener.open(bytes);
      if (opened === undefined) return 'invalid_or_expired';

      const now = BigInt(Date.now());
      for (const expiry of this.tokens.keys()) {
        if (expiry * millisecondsPerSecond <= now) this.tokens.delete(expiry);
      }
      const { expiresAt, issuedAt } = opened;
      const lifetime = expiresAt - issuedAt;
      const allowance = lifetime < 1n ? 1n : lifetime < 5n ? lifetime : 5n;
      const issuedAtMs = issuedAt * millisecondsPerSecond;
      if (
        lifetime < 0n ||
        lifetime > 61n ||
        expiresAt * millisecondsPerSecond <= now ||
        issuedAtMs < BigInt(this.startedAt) - allowance * millisecondsPerSecond ||
        issuedAtMs > now + allowance * millisecondsPerSecond
      ) {
        return 'invalid_or_expired';
      }
      if (opened.clientId !== clientId) return 'wrong_client';
      if (opened.spotAddress !== this.spotAddress) return 'wrong_server';

      const hash = createHash('sha256')
        .update(bytes.subarray(consumptionKeyStart, consumptionKeyEnd))
        .digest('hex');
      let bucket = this.tokens.get(expiresAt);
      if (bucket?.has(hash) === true) return 'spent';
      if (bucket === undefined) {
        bucket = new Map();
        this.tokens.set(expiresAt, bucket);
      }
      const reservation = { expiresAt, hash };
      bucket.set(hash, reservation);
      return {
        reservation,
        claims: {
          clientId: opened.clientId,
          spotAddress: opened.spotAddress,
          issuedAt: new Date(Number(issuedAtMs)),
          applicationData: opened.applicationData
        }
      };
    } finally {
      bytes.fill(0);
    }
  }

  release(reservation: Reservation): void {
    const bucket = this.tokens.get(reservation.expiresAt);
    if (bucket?.get(reservation.hash) !== reservation) return;
    bucket.delete(reservation.hash);
    if (bucket.size === 0) this.tokens.delete(reservation.expiresAt);
  }

  record(result: Rejected | 'accepted'): void {
    this.metrics?.count(METRIC_NAMES.StreamConnectTokenValidations, 1, { result });
    logger.emit({
      eventName: 'zlink.stream.connect_token.validation',
      severityNumber: result === 'accepted' ? SeverityNumber.INFO : SeverityNumber.WARN,
      body: 'STREAM connect token validation',
      attributes: { result, node_name: this.nodeName }
    });
  }
}

export class SessionConnectTokens implements ZLinkConnectTokens {
  private authentication: Authentication | undefined;
  private authenticated = false;

  constructor(
    private readonly verification: ConnectTokenVerification | undefined,
    private readonly isClosed: () => boolean
  ) {}

  tryVerify(token: Uint8Array, clientId: bigint): ZLinkConnectTokenClaims | undefined {
    const authentication = this.authentication;
    if (
      this.verification === undefined ||
      authentication === undefined ||
      authenticationScope.getStore() !== authentication ||
      this.isClosed()
    ) {
      return undefined;
    }
    if (this.authenticated || authentication.reservation !== undefined) {
      this.verification.record('spent');
      return undefined;
    }
    const result = this.verification.reserve(token, clientId);
    if (typeof result === 'string') {
      this.verification.record(result);
      return undefined;
    }
    authentication.reservation = result.reservation;
    this.verification.record('accepted');
    return result.claims;
  }

  async dispatch(handler: () => Promise<void>): Promise<void> {
    const authentication: Authentication = { outcome: 'unbound' };
    this.authentication = authentication;
    let succeeded = false;
    try {
      await authenticationScope.run(authentication, handler);
      succeeded = true;
    } finally {
      this.finish(succeeded);
    }
  }

  async bind<T>(bind: () => Promise<T>, signal?: AbortSignal): Promise<T> {
    if (this.verification === undefined) return bind();
    const authentication = this.authentication;
    if (
      this.isClosed() ||
      (!this.authenticated &&
        (authentication?.reservation === undefined ||
          authenticationScope.getStore() !== authentication))
    ) {
      throw new ZLinkFrameworkException(
        ZLinkFrameworkErrorKind.InvalidOperation,
        'Authentication failed.'
      );
    }
    try {
      const actor = await bind();
      if (authentication !== undefined && authentication.outcome !== 'failed') {
        authentication.outcome = signal?.aborted === true ? 'failed' : 'bound';
      }
      return actor;
    } catch (error) {
      if (authentication !== undefined) authentication.outcome = 'failed';
      throw error;
    }
  }

  finish(succeeded: boolean): void {
    const authentication = this.authentication;
    this.authentication = undefined;
    const reservation = authentication?.reservation;
    if (authentication === undefined || reservation === undefined) return;
    authentication.reservation = undefined;

    if (succeeded && authentication.outcome === 'bound' && !this.isClosed()) {
      this.authenticated = true;
    } else {
      this.verification!.release(reservation);
    }
  }
}
