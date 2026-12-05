import { join, resolve } from 'node:path';
import { ZLinkConfigurationException } from '../../contracts/Configuration/ConfigurationException';

export interface OpenedConnectToken {
  readonly clientId: bigint;
  readonly spotAddress: string;
  readonly issuedAt: bigint;
  readonly expiresAt: bigint;
  readonly applicationData: Uint8Array;
}

interface ConnectTokenAddon {
  open(
    protocolId: bigint,
    token: Buffer,
    key: Buffer
  ):
    | {
        clientId: bigint;
        spotAddress: string;
        expiresAt: bigint;
        userData: Buffer;
      }
    | undefined;
}

const applicationOffset = 10;
const maximumUnixSeconds = 253402300799n;

export class ConnectTokenOpener {
  readonly #addon: ConnectTokenAddon;
  readonly #key: Buffer;
  readonly #previousKey: Buffer | undefined;

  constructor(
    private readonly protocolId: bigint,
    key: Uint8Array,
    previousKey: Uint8Array | undefined
  ) {
    const nativeDirectory =
      process.env.ZLINK_UDP_NATIVE_DIR ??
      join(__dirname, '../../../native', process.platform === 'win32' ? 'bin' : 'lib');
    try {
      this.#addon = require(
        resolve(nativeDirectory, 'zlink_connect_token.node')
      ) as ConnectTokenAddon;
    } catch (error) {
      const code = (error as NodeJS.ErrnoException).code;
      if (code !== 'MODULE_NOT_FOUND' && code !== 'ERR_DLOPEN_FAILED') throw error;
      throw new ZLinkConfigurationException('Cannot load the STREAM connect token verifier.');
    }
    this.#key = Buffer.from(key);
    this.#previousKey = previousKey === undefined ? undefined : Buffer.from(previousKey);
  }

  open(token: Buffer): OpenedConnectToken | undefined {
    const opened =
      this.#addon.open(this.protocolId, token, this.#key) ??
      (this.#previousKey === undefined
        ? undefined
        : this.#addon.open(this.protocolId, token, this.#previousKey));
    if (opened === undefined) return undefined;

    const { clientId, spotAddress, expiresAt, userData } = opened;
    try {
      const issuedAt = userData.readBigUInt64LE(0);
      const end = applicationOffset + userData.readUInt16LE(8);
      if (
        end > userData.length ||
        userData.subarray(end).some((byte) => byte !== 0) ||
        issuedAt > maximumUnixSeconds ||
        expiresAt > maximumUnixSeconds
      ) {
        return undefined;
      }
      return {
        clientId,
        spotAddress,
        issuedAt,
        expiresAt,
        applicationData: Uint8Array.from(userData.subarray(applicationOffset, end))
      };
    } finally {
      userData.fill(0);
    }
  }
}
