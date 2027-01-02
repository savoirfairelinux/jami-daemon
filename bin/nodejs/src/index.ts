/*
 * Copyright (C) 2022-2026 Savoir-faire Linux Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as
 * published by the Free Software Foundation; either version 3 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public
 * License along with this program.  If not, see
 * <https://www.gnu.org/licenses/>.
 */

/**
 * TypeScript definitions for the Jami daemon SWIG Node.js addon (jamid.node).
 *
 * This module is the single source of truth for SWIG type definitions,
 * conversion helpers, and the JamiSwig interface. Used by both the server
 * and the SDK.
 */

import { createRequire } from 'node:module'

/**
 * Signals emitted by the Jami daemon.
 *
 * The definition of signals can be found in `daemon/bin/nodejs/callback.h`.
 */
export enum DataTransferError {
  success = 0,
  unknown = 1,
  io = 2,
  invalid_argument = 3,
}

/** Flags that may be combined in the options passed to init(). */
export enum JamiInitFlag {
  Debug = 1 << 0,
  ConsoleLog = 1 << 1,
  NoLocalAudio = 1 << 6,
  NoLocalVideo = 1 << 7,
  NoLocalMedia = NoLocalAudio | NoLocalVideo,
}

/**
 * Signals emitted by the Jami daemon.
 *
 * The definition of signals can be found in `daemon/bin/nodejs/callback.h`.
 */
export enum JamiSignal {
  // libjami::ConfigurationSignal
  AccountsChanged = 'AccountsChanged',
  AccountDetailsChanged = 'AccountDetailsChanged',
  AccountMetadataChanged = 'AccountMetadataChanged',
  ContactMetadataChanged = 'ContactMetadataChanged',
  ActiveCallsChanged = 'ActiveCallsChanged',
  AccountProfileReceived = 'AccountProfileReceived',
  RegistrationStateChanged = 'RegistrationStateChanged',
  ComposingStatusChanged = 'ComposingStatusChanged',
  IncomingTrustRequest = 'IncomingTrustRequest',
  ContactAdded = 'ContactAdded',
  ContactRemoved = 'ContactRemoved',
  ExportOnRingEnded = 'ExportOnRingEnded',
  NameRegistrationEnded = 'NameRegistrationEnded',
  RegisteredNameFound = 'RegisteredNameFound',
  VolatileDetailsChanged = 'VolatileDetailsChanged',
  KnownDevicesChanged = 'KnownDevicesChanged',
  IncomingAccountMessage = 'IncomingAccountMessage',
  AccountMessageStatusChanged = 'AccountMessageStatusChanged',
  ProfileReceived = 'ProfileReceived',
  DeviceAuthStateChanged = 'DeviceAuthStateChanged',
  AddDeviceStateChanged = 'AddDeviceStateChanged',
  UserSearchEnded = 'UserSearchEnded',
  DeviceRevocationEnded = 'DeviceRevocationEnded',
  ClearCache = 'ClearCache',

  // libjami::CallSignal
  StateChange = 'StateChange',
  CallStateChanged = 'CallStateChanged',
  IncomingMessage = 'IncomingMessage',
  IncomingCall = 'IncomingCall',
  IncomingCallWithMedia = 'IncomingCallWithMedia',
  MediaChangeRequested = 'MediaChangeRequested',
  RemoteSdpReceived = 'RemoteSdpReceived',
  VideoOrientationChanged = 'VideoOrientationChanged',
  ConferenceCreated = 'ConferenceCreated',
  ConferenceChanged = 'ConferenceChanged',
  ConferenceRemoved = 'ConferenceRemoved',
  ExternalMediaConferenceHostAnswer = 'ExternalMediaConferenceHostAnswer',
  ExternalMediaConferenceHostReady = 'ExternalMediaConferenceHostReady',
  ExternalMediaConferenceHostFailure = 'ExternalMediaConferenceHostFailure',
  ExternalMediaPromotionAccepted = 'ExternalMediaPromotionAccepted',
  ExternalMediaPromotionReady = 'ExternalMediaPromotionReady',
  ExternalMediaPromotionFailure = 'ExternalMediaPromotionFailure',
  ExternalMediaDemotionAccepted = 'ExternalMediaDemotionAccepted',
  ExternalMediaDemotionReady = 'ExternalMediaDemotionReady',
  ExternalMediaDemotionFailure = 'ExternalMediaDemotionFailure',

  // libjami::ConversationSignal
  ConversationLoaded = 'ConversationLoaded',
  SwarmLoaded = 'SwarmLoaded',
  MessagesFound = 'MessagesFound',
  SwarmMessageReceived = 'SwarmMessageReceived',
  SwarmMessageUpdated = 'SwarmMessageUpdated',
  ReactionAdded = 'ReactionAdded',
  ReactionRemoved = 'ReactionRemoved',
  ConversationProfileUpdated = 'ConversationProfileUpdated',
  CollaborativeDocumentRenamed = 'CollaborativeDocumentRenamed',
  CollaborativeDocumentRemoved = 'CollaborativeDocumentRemoved',
  CollaborativeAttachmentAdded = 'CollaborativeAttachmentAdded',
  CollaborativeDocumentUpdate = 'CollaborativeDocumentUpdate',
  CollaborativeAwarenessChanged = 'CollaborativeAwarenessChanged',
  CollaborativeParticipantLeft = 'CollaborativeParticipantLeft',
  ConversationRequestReceived = 'ConversationRequestReceived',
  ConversationRequestDeclined = 'ConversationRequestDeclined',
  ConversationAdded = 'ConversationAdded',
  ConversationReady = 'ConversationReady',
  ConversationRemoved = 'ConversationRemoved',
  ConversationMemberEvent = 'ConversationMemberEvent',
  OnConversationError = 'OnConversationError',
  ConferenceInfosUpdated = 'ConferenceInfosUpdated',

  // libjami::DataTransferSignal
  DataTransferEvent = 'DataTransferEvent',
  OutgoingFileTransferEvent = 'OutgoingFileTransferEvent',

  // libjami::PresenceSignal
  SubscriptionStateChanged = 'SubscriptionStateChanged',
  NearbyPeerNotification = 'NearbyPeerNotification',
  NewBuddyNotification = 'NewBuddyNotification',
  NewServerSubscriptionRequest = 'NewServerSubscriptionRequest',
  ServerError = 'ServerError',

  // libjami::ServiceSignal
  PeerServicesReceived = 'PeerServicesReceived',
  ServiceTunnelOpened = 'ServiceTunnelOpened',
  ServiceTunnelClosed = 'ServiceTunnelClosed',
}

export interface ExternalMediaConferenceSignals {
  [JamiSignal.ExternalMediaConferenceHostAnswer]: [accountId: string, requestId: string, conferenceId: string, sdp: string]
  [JamiSignal.ExternalMediaConferenceHostReady]: [accountId: string, requestId: string, conferenceId: string]
  [JamiSignal.ExternalMediaConferenceHostFailure]: [accountId: string, requestId: string, error: string]
  [JamiSignal.ExternalMediaPromotionAccepted]: [accountId: string, callId: string, requestId: string]
  [JamiSignal.ExternalMediaPromotionReady]: [accountId: string, callId: string, requestId: string]
  [JamiSignal.ExternalMediaPromotionFailure]: [accountId: string, callId: string, requestId: string, reason: string]
  [JamiSignal.ExternalMediaDemotionAccepted]: [accountId: string, callId: string, requestId: string, sdpAnswer: string]
  [JamiSignal.ExternalMediaDemotionReady]: [accountId: string, callId: string, requestId: string]
  [JamiSignal.ExternalMediaDemotionFailure]: [accountId: string, callId: string, requestId: string, reason: string]
}

// ── Generic SWIG collection types ───────────────────────────

export interface Constructable<T> {
  new (): T
}

interface SwigVect<T> {
  size(): number
  get(index: number): T | undefined
  add(value: T): void
}

interface SwigMap<T, U> {
  keys(): SwigVect<T>
  get(key: T): U | undefined
  set(key: T, value: U): void
}

export type StringVect = SwigVect<string>
export type StringMap = SwigMap<string, string>
export type VectMap = SwigVect<StringMap>
export interface Blob extends SwigVect<number> {
  add(byte: number): void
}
export interface BlobMap {
  keys(): SwigVect<string>
  // eslint-disable-next-line camelcase -- SWIG method name
  has_key(key: string): boolean
  get(key: string): Blob
  set(key: string, value: Blob): void
}

// ── Conversion helpers ──────────────────────────────────────

function* swigVectToIt<T>(swigVect: SwigVect<T>) {
  const size = swigVect.size()
  for (let i = 0; i < size; i++) {
    yield swigVect.get(i)!
  }
}

function* swigMapToIt<T, U>(swigMap: SwigMap<T, U>) {
  const keys = swigVectToIt(swigMap.keys())
  for (const key of keys) {
    const value = swigMap.get(key)!
    yield [key, value]
  }
}

export function stringVectToArray(stringVect: StringVect): string[] {
  return Array.from(swigVectToIt(stringVect))
}

export function stringMapToRecord(stringMap: StringMap): Record<string, string> {
  const record: Record<string, string> = {}
  for (const [key, value] of swigMapToIt(stringMap)) {
    record[key] = value
  }
  return record
}

export function vectMapToRecordArray(vectMap: VectMap): Record<string, string>[] {
  const records = []
  for (const stringMap of swigVectToIt(vectMap)) {
    records.push(stringMapToRecord(stringMap))
  }
  return records
}

export interface JamiInitOptions {
  flags?: number
}

// ── JamiSwig interface ──────────────────────────────────────

/**
 * Non-exhaustive list of properties for the SWIG-generated native addon.
 *
 * The full list of methods can be found in SWIG interface files (`.i`) in `daemon/bin/nodejs`.
 */
export interface JamiSwig {
  init(args: Record<string, unknown>, options?: JamiInitOptions): void
  fini(): void

  monitor(continuous: boolean): void
  connectivityChanged(): void

  clearCache(accountId: string, conversationId: string): void

  // Accounts
  getAccountDetails(accountId: string): StringMap
  getAccountMetadata(accountId: string, metadata: BlobMap): boolean
  setAccountMetadata(accountId: string, updates: BlobMap): boolean
  getContactMetadata(accountId: string, contactId: string, metadata: BlobMap): boolean
  setContactMetadata(accountId: string, contactId: string, updates: BlobMap): boolean
  getVolatileAccountDetails(accountId: string): StringMap
  setAccountDetails(accountId: string, details: StringMap): void
  addAccount(details: StringMap): string
  removeAccount(accountId: string): void
  updateProfile(
    accountId: string,
    displayName: string,
    avatarPath: string,
    fileType: string,
    botOwner: string,
    flag: number,
  ): void
  getAccountList(): StringVect

  // Account text messages
  sendAccountTextMessage(accountId: string, contactId: string, message: StringMap, flag: number): void

  // Name service
  lookupName(accountId: string, nameserver: string, username: string): boolean
  lookupAddress(accountId: string, nameserver: string, address: string): boolean
  registerName(accountId: string, username: string, scheme: string, password: string): boolean
  searchUser(accountId: string, query: string): boolean

  // Devices
  getKnownRingDevices(accountId: string): StringMap
  revokeDevice(accountId: string, deviceId: string, scheme: string, password: string): boolean
  addDevice(accountId: string, uri: string): boolean
  confirmAddDevice(accountId: string, opId: number): boolean
  cancelAddDevice(accountId: string, opId: number): boolean
  provideAccountAuthentication(accountId: string, credentials: string, scheme: string): boolean

  // Contacts
  addContact(accountId: string, contactId: string): void
  removeContact(accountId: string, contactId: string, ban: boolean): void
  getContacts(accountId: string): VectMap
  getContactDetails(accountId: string, contactId: string): StringMap
  sendTrustRequest(accountId: string, to: string, payload: Blob): void
  acceptTrustRequest(accountId: string, from: string): boolean
  discardTrustRequest(accountId: string, from: string): boolean
  getTrustRequests(accountId: string): VectMap

  // Default moderators
  getDefaultModerators(accountId: string): StringVect
  setDefaultModerator(accountId: string, uri: string, state: boolean): void

  // Conversations
  startConversation(accountId: string): string
  startFeedConversation(accountId: string, profile: StringMap, inviteAllContacts: boolean): string
  getConversations(accountId: string): StringVect
  conversationInfos(accountId: string, conversationId: string): StringMap
  getConversationMembers(accountId: string, conversationId: string): VectMap
  getConversationPermissions(accountId: string, conversationId: string): StringVect
  getActiveCalls(accountId: string, conversationId: string): VectMap
  createCollaborativeDocument(accountId: string, conversationId: string, name: string, mimeType: string): Promise<string>
  openCollaborativeDocument(accountId: string, conversationId: string, documentId: string): Buffer
  closeCollaborativeDocument(accountId: string, conversationId: string, documentId: string): void
  setCollaborativeAwareness(accountId: string, conversationId: string, documentId: string, state: string): void
  applyCollaborativeUpdate(accountId: string, conversationId: string, documentId: string, update: Uint8Array): void
  addCollaborativeAttachment(accountId: string, conversationId: string, documentId: string, data: Uint8Array): string
  collaborativeDocumentState(accountId: string, conversationId: string, documentId: string): Buffer
  collaborativeAttachment(accountId: string, conversationId: string, documentId: string, attachmentId: string): Buffer
  collaborativeDocumentName(accountId: string, conversationId: string, documentId: string): string
  removeCollaborativeDocument(accountId: string, conversationId: string, documentId: string): boolean
  setCollaborativeDocumentName(accountId: string, conversationId: string, documentId: string, name: string): void
  getCollaborativeDocuments(accountId: string, conversationId: string): VectMap
  getCollaborativeDocumentHistory(accountId: string, conversationId: string, documentId: string, max: number): VectMap
  collaborativeDocumentStateAt(accountId: string, conversationId: string, documentId: string, commitId: string): Buffer
  removeConversation(accountId: string, conversationId: string): void
  updateConversationInfos(accountId: string, conversationId: string, infos: StringMap): void
  searchConversation(
    accountId: string,
    conversationId: string,
    author: string,
    lastId: string,
    regexSearch: string,
    type: string,
    after: number,
    before: number,
    maxResult: number,
    flag: number,
  ): number

  // Conversation requests
  getConversationRequests(accountId: string): VectMap
  acceptConversationRequest(accountId: string, conversationId: string): void
  declineConversationRequest(accountId: string, conversationId: string): void

  // Conversation members
  addConversationMember(accountId: string, conversationId: string, uri: string, silent?: boolean): void
  removeConversationMember(accountId: string, conversationId: string, uri: string): void

  // Conversation preferences
  getConversationPreferences(accountId: string, conversationId: string): StringMap
  setConversationPreferences(accountId: string, conversationId: string, preferences: StringMap): void

  // Messages
  sendMessage(accountId: string, conversationId: string, message: string, replyTo: string, flag: number): void
  loadConversationMessages(accountId: string, conversationId: string, fromMessage: string, n: number): number
  loadConversation(accountId: string, conversationId: string, fromMessage: string, n: number): number
  loadSwarmUntil(accountId: string, conversationId: string, fromMessage: string, toMessage: string): number
  setIsComposing(accountId: string, conversationId: string, isWriting: boolean): void
  setMessageDisplayed(accountId: string, conversationId: string, messageId: string, status: number): boolean

  // Calls
  getCallList(accountId: string): StringVect
  getCallDetails(accountId: string, callId: string): StringMap
  placeCallWithMedia(accountId: string, to: string, mediaList: VectMap): string
  placeCallWithExternalMedia(accountId: string, to: string, sdpOffer: string): string
  acceptWithMedia(accountId: string, callId: string, mediaList: VectMap): boolean
  acceptWithExternalMedia(accountId: string, callId: string, sdpAnswer: string): boolean
  answerMediaChangeRequestWithExternalMedia(accountId: string, callId: string, sdpAnswer: string): boolean
  setVideoOrientation(accountId: string, callId: string, streamIdx: number, rotation: number): boolean
  muteLocalMedia(accountId: string, callId: string, mediaType: string, muted: boolean): boolean
  refuse(accountId: string, callId: string): boolean
  hangUp(accountId: string, callId: string): boolean
  joinParticipant(accountId: string, selectedCallId: string, account2Id: string, draggedCallId: string): boolean
  addParticipant(accountId: string, callId: string, account2Id: string, conferenceId: string): boolean
  detachParticipant(accountId: string, callId: string): boolean
  getConferenceList(accountId: string): StringVect
  getParticipantList(accountId: string, conferenceId: string): StringVect
  getConferenceId(accountId: string, callId: string): string
  getConferenceDetails(accountId: string, conferenceId: string): StringMap
  getConferenceInfos(accountId: string, conferenceId: string): VectMap
  startExternalMediaConference(accountId: string, conversationId: string, requestId: string, sdp: string): boolean
  cancelExternalMediaConference(accountId: string, requestId: string): boolean
  getExternalMediaPromotionState(accountId: string, callId: string): 'AUDIO_ONLY' | 'AUDIO_VIDEO' | 'UNSUPPORTED_MEDIA' | 'UNAVAILABLE'
  requestExternalMediaPromotion(accountId: string, callId: string, requestId: string): boolean
  cancelExternalMediaPromotion(accountId: string, callId: string, requestId: string): boolean
  requestExternalMediaDemotion(accountId: string, callId: string, conferenceId: string, requestId: string, sdpOffer: string): boolean
  completeExternalMediaDemotion(accountId: string, callId: string, requestId: string): boolean
  addNativeToExternalMediaConference(accountId: string, callId: string, requestId: string): boolean
  placeExternalMediaConferenceCall(accountId: string, to: string, requestId: string, isVideo?: boolean): string
  getNativeCallMediaState(accountId: string, callId: string): 'WAITING' | 'READY' | 'UNAVAILABLE'
  hangUpConference(accountId: string, confId: string): boolean

  // File transfer
  sendFile(accountId: string, conversationId: string, path: string, displayName: string, replyTo: string): void
  downloadFile(accountId: string, conversationId: string, interactionId: string, fileId: string, path: string): number
  cancelDataTransfer(accountId: string, conversationId: string, fileId: string): DataTransferError
  fileTransferInfo(
    accountId: string,
    conversationId: string,
    fileId: string,
    path_out: string,
    total_out: number,
    progress_out: number,
  ): DataTransferError

  // Presence
  publish(accountId: string, status: boolean, note: string): void
  answerServerRequest(uri: string, flag: boolean): void
  subscribeBuddy(accountId: string, uri: string, flag: boolean): void
  getSubscriptions(accountId: string): VectMap
  setSubscriptions(accountId: string, uris: string[]): void

  // Shared services
  addSharedService(accountId: string, details: StringMap): string
  updateSharedService(accountId: string, details: StringMap): boolean
  removeSharedService(accountId: string, serviceId: string): boolean
  getSharedServices(accountId: string): VectMap
  queryPeerServices(accountId: string, peerUri: string): number
  openServiceTunnel(
    accountId: string,
    peerUri: string,
    deviceId: string,
    serviceId: string,
    serviceName: string,
    localPort: number,
  ): string
  closeServiceTunnel(accountId: string, tunnelId: string): boolean

  // Constructors for SWIG types
  StringMap: Constructable<StringMap>
  VectMap: Constructable<VectMap>
  Blob: Constructable<Blob>
  BlobMap: Constructable<BlobMap>
}

// ── Native module loader ────────────────────────────────────

/**
 * Load the Jami native addon (`jamid.node`) for the current platform.
 *
 * Attempts to load a platform-specific package
 * (e.g. `@savoirfairelinux/jami-core-linux-x64`), which is installed via
 * `optionalDependencies` on matching platforms.
 */
export function loadNativeModule(): JamiSwig {
  const require = createRequire(import.meta.url)
  const platform = process.platform
  const arch = process.arch
  const packageName = `@savoirfairelinux/jami-core-${platform}-${arch}`

  try {
    return require(packageName) as JamiSwig
  } catch (error: unknown) {
    const reason = error instanceof Error ? error.message : String(error)
    throw new Error(`Failed to load Jami native module for ${platform}-${arch} ` + `(${packageName}): ${reason}`)
  }
}
