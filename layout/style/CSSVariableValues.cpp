/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* computed CSS Variable values */

#include "CSSVariableValues.h"

#include "CSSVariableResolver.h"
#include "mozilla/HashFunctions.h"
#include "nsTHashtable.h"
#include "PLDHashTable.h"

namespace mozilla {

// Deeper chains are flattened into a single layer when they change again.
static const uint32_t kMaxLayerDepth = 6;

// A variable name with its hash, computed once per lookup and reused for
// every layer.
struct CSSVariableValues::Key
{
  const nsAString* mName;
  PLDHashNumber mHash;

  explicit Key(const nsAString& aName)
    : mName(&aName)
    , mHash(HashString(aName.BeginReading(), aName.Length()))
  {}
};

class CSSVariableValues::NameEntry : public PLDHashEntryHdr
{
public:
  typedef const Key& KeyType;
  typedef const Key* KeyTypePointer;

  explicit NameEntry(KeyTypePointer aKey)
    : mName(*aKey->mName)
    , mHash(aKey->mHash)
    , mIndex(0)
  {}
  NameEntry(const NameEntry& aOther)
    : mName(aOther.mName)
    , mHash(aOther.mHash)
    , mIndex(aOther.mIndex)
  {}
  ~NameEntry() {}

  bool KeyEquals(KeyTypePointer aKey) const
  {
    return mHash == aKey->mHash && mName.Equals(*aKey->mName);
  }
  static KeyTypePointer KeyToPointer(KeyType aKey) { return &aKey; }
  static PLDHashNumber HashKey(KeyTypePointer aKey) { return aKey->mHash; }
  enum { ALLOW_MEMMOVE = true };

  nsString mName;
  PLDHashNumber mHash;
  uint32_t mIndex;  // into Layer::mVariables
};

class CSSVariableValues::Layer final
{
public:
  explicit Layer(Layer* aParent)
    : mRefCnt(0)
    , mParent(aParent)
    , mDepth(aParent ? aParent->mDepth + 1 : 1)
    , mMergedValid(false)
  {}

  void AddRef() { ++mRefCnt; }
  void Release()
  {
    if (--mRefCnt == 0) {
      delete this;
    }
  }
  // Referenced by more than one object or by a layer on top of it.
  bool IsShared() const { return mRefCnt > 1; }

  // Sets aName in this layer (the caller makes sure it may change it).
  void Set(const Key& aKey, const nsAString& aName, const nsString& aValue,
           nsCSSTokenSerializationType aFirstToken,
           nsCSSTokenSerializationType aLastToken, bool aRemoved)
  {
    NameEntry* entry = mIDs.GetEntry(aKey);
    if (!entry) {
      entry = mIDs.PutEntry(aKey);
      entry->mIndex = mVariables.Length();
      mVariables.AppendElement(Variable(aName, aValue, aFirstToken, aLastToken));
    }
    Variable& v = mVariables[entry->mIndex];
    v.mValue = aValue;
    v.mFirstToken = aFirstToken;
    v.mLastToken = aLastToken;
    v.mRemoved = aRemoved;
    mMergedValid = false;
    mMerged.Clear();
  }

  // All visible variables of this layer and the ones below, in index order.
  // Only a layer without layers on top of it and with a single owner can
  // change (see MutableTop), so the list stays valid for every other layer
  // and is shared by all objects holding the layer.
  const nsTArray<const Variable*>& Merged();

  uint32_t mRefCnt;
  RefPtr<Layer> mParent;
  uint32_t mDepth;
  nsTHashtable<NameEntry> mIDs;
  nsTArray<Variable> mVariables;
  nsTArray<const Variable*> mMerged;
  bool mMergedValid;

private:
  ~Layer() {}
};

const nsTArray<const CSSVariableValues::Variable*>&
CSSVariableValues::Layer::Merged()
{
  if (mMergedValid) {
    return mMerged;
  }
  mMerged.Clear();
  AutoTArray<const Layer*, kMaxLayerDepth + 1> chain;
  for (const Layer* layer = this; layer; layer = layer->mParent) {
    chain.AppendElement(layer);
  }
  // Lower layers first; a higher layer replaces a variable in place, so
  // indexes stay as they were when variables were added one by one.
  nsTHashtable<NameEntry> positions;
  for (size_t c = chain.Length(); c-- > 0; ) {
    const Layer* layer = chain[c];
    for (size_t i = 0, n = layer->mVariables.Length(); i < n; i++) {
      const Variable* v = &layer->mVariables[i];
      Key key(v->mVariableName);
      NameEntry* entry = positions.GetEntry(key);
      if (entry) {
        mMerged[entry->mIndex] = v;
      } else {
        entry = positions.PutEntry(key);
        entry->mIndex = mMerged.Length();
        mMerged.AppendElement(v);
      }
    }
  }
  size_t kept = 0;
  for (size_t i = 0, n = mMerged.Length(); i < n; i++) {
    if (!mMerged[i]->mRemoved) {
      mMerged[kept++] = mMerged[i];
    }
  }
  mMerged.SetLength(kept);
  mMergedValid = true;
  return mMerged;
}

CSSVariableValues::CSSVariableValues()
{
  MOZ_COUNT_CTOR(CSSVariableValues);
}

CSSVariableValues::CSSVariableValues(const CSSVariableValues& aOther)
  : mLayer(aOther.mLayer)
{
  MOZ_COUNT_CTOR(CSSVariableValues);
}

CSSVariableValues::~CSSVariableValues()
{
  MOZ_COUNT_DTOR(CSSVariableValues);
}

CSSVariableValues&
CSSVariableValues::operator=(const CSSVariableValues& aOther)
{
  if (this == &aOther) {
    return *this;
  }

  mLayer = aOther.mLayer;
  return *this;
}

const CSSVariableValues::Variable*
CSSVariableValues::Find(const nsAString& aName) const
{
  if (!mLayer) {
    return nullptr;
  }
  Key key(aName);
  for (const Layer* layer = mLayer; layer; layer = layer->mParent) {
    NameEntry* entry = layer->mIDs.GetEntry(key);
    if (entry) {
      const Variable& v = layer->mVariables[entry->mIndex];
      return v.mRemoved ? nullptr : &v;
    }
  }
  return nullptr;
}

CSSVariableValues::Layer*
CSSVariableValues::NewFlattenedLayer() const
{
  const nsTArray<const Variable*>& merged = Merged();
  Layer* layer = new Layer(nullptr);
  for (size_t i = 0, n = merged.Length(); i < n; i++) {
    const Variable* v = merged[i];
    layer->Set(Key(v->mVariableName), v->mVariableName, v->mValue,
               v->mFirstToken, v->mLastToken, false);
  }
  return layer;
}

CSSVariableValues::Layer*
CSSVariableValues::MutableTop()
{
  if (!mLayer) {
    mLayer = new Layer(nullptr);
  } else if (mLayer->IsShared()) {
    if (mLayer->mDepth >= kMaxLayerDepth) {
      RefPtr<Layer> flat = NewFlattenedLayer();
      mLayer = flat;
    } else {
      RefPtr<Layer> top = new Layer(mLayer);
      mLayer = top;
    }
  }
  return mLayer;
}

const nsTArray<const CSSVariableValues::Variable*>&
CSSVariableValues::Merged() const
{
  static const nsTArray<const Variable*> sNoVariables;
  return mLayer ? mLayer->Merged() : sNoVariables;
}

bool
CSSVariableValues::TopVariablesMatch(const CSSVariableValues& aOther) const
{
  const nsTArray<Variable>& top = mLayer->mVariables;
  for (size_t i = 0, n = top.Length(); i < n; i++) {
    const Variable* mine = top[i].mRemoved ? nullptr : &top[i];
    const Variable* theirs = aOther.Find(top[i].mVariableName);
    if (!mine != !theirs) {
      return false;
    }
    if (mine && !mine->mValue.Equals(theirs->mValue)) {
      return false;
    }
  }
  return true;
}

CSSVariableValues::Layer*
CSSVariableValues::sEqualLayers[2 * CSSVariableValues::kEqualPairs];
uint32_t CSSVariableValues::sNextEqualPair;

/* static */ bool
CSSVariableValues::KnownEqual(const Layer* aA, const Layer* aB)
{
  for (uint32_t i = 0; i < 2 * kEqualPairs; i += 2) {
    if ((sEqualLayers[i] == aA && sEqualLayers[i + 1] == aB) ||
        (sEqualLayers[i] == aB && sEqualLayers[i + 1] == aA)) {
      return true;
    }
  }
  return false;
}

/* static */ void
CSSVariableValues::RememberEqual(Layer* aA, Layer* aB)
{
  uint32_t i = 2 * sNextEqualPair;
  sNextEqualPair = (sNextEqualPair + 1) % kEqualPairs;
  aA->AddRef();
  aB->AddRef();
  Layer* oldA = sEqualLayers[i];
  Layer* oldB = sEqualLayers[i + 1];
  sEqualLayers[i] = aA;
  sEqualLayers[i + 1] = aB;
  if (oldA) {
    oldA->Release();
  }
  if (oldB) {
    oldB->Release();
  }
}

bool
CSSVariableValues::operator==(const CSSVariableValues& aOther) const
{
  if (mLayer == aOther.mLayer) {
    return true;
  }

  if (mLayer && aOther.mLayer) {
    if (KnownEqual(mLayer, aOther.mLayer)) {
      return true;
    }
    // Two changed copies of the same (or of equal) variables can only
    // differ in what their own top layers set.
    Layer* parent = mLayer->mParent;
    Layer* otherParent = aOther.mLayer->mParent;
    if (parent && otherParent &&
        (parent == otherParent || KnownEqual(parent, otherParent))) {
      if (!TopVariablesMatch(aOther) || !aOther.TopVariablesMatch(*this)) {
        return false;
      }
      RememberEqual(mLayer, aOther.mLayer);
      return true;
    }
  }

  const nsTArray<const Variable*>& mine = Merged();
  if (mine.Length() != aOther.Merged().Length()) {
    return false;
  }
  for (size_t i = 0, n = mine.Length(); i < n; i++) {
    const Variable* theirs = aOther.Find(mine[i]->mVariableName);
    if (!theirs || !mine[i]->mValue.Equals(theirs->mValue)) {
      return false;
    }
  }
  if (mLayer && aOther.mLayer) {
    RememberEqual(mLayer, aOther.mLayer);
  }
  return true;
}

size_t
CSSVariableValues::Count() const
{
  return Merged().Length();
}

bool
CSSVariableValues::Get(const nsAString& aName, nsString& aValue) const
{
  const Variable* v = Find(aName);
  if (!v) {
    return false;
  }
  aValue = v->mValue;
  return true;
}

bool
CSSVariableValues::Get(const nsAString& aName,
                       nsString& aValue,
                       nsCSSTokenSerializationType& aFirstToken,
                       nsCSSTokenSerializationType& aLastToken) const
{
  const Variable* v = Find(aName);
  if (!v) {
    return false;
  }
  aValue = v->mValue;
  aFirstToken = v->mFirstToken;
  aLastToken = v->mLastToken;
  return true;
}

void
CSSVariableValues::GetVariableAt(size_t aIndex, nsAString& aName) const
{
  aName = Merged()[aIndex]->mVariableName;
}

void
CSSVariableValues::Put(const nsAString& aName,
                       nsString aValue,
                       nsCSSTokenSerializationType aFirstToken,
                       nsCSSTokenSerializationType aLastToken)
{
  const Variable* old = Find(aName);
  if (old && old->mFirstToken == aFirstToken &&
      old->mLastToken == aLastToken && old->mValue.Equals(aValue)) {
    // Unchanged: keep sharing the layers.
    return;
  }
  // Copy the name first: aName may live in a layer that MutableTop() drops.
  nsString name(aName);
  Layer* top = MutableTop();
  top->Set(Key(name), name, aValue, aFirstToken, aLastToken, false);
}

void
CSSVariableValues::Remove(const nsAString& aName)
{
  if (!Find(aName)) {
    return;
  }
  nsString name(aName);
  Layer* top = MutableTop();
  top->Set(Key(name), name, nsString(), eCSSTokenSerialization_Nothing,
           eCSSTokenSerialization_Nothing, true);
}

void
CSSVariableValues::AddVariablesToResolver(CSSVariableResolver* aResolver) const
{
  const nsTArray<const Variable*>& merged = Merged();
  for (size_t i = 0, n = merged.Length(); i < n; i++) {
    aResolver->Put(merged[i]->mVariableName,
                   merged[i]->mValue,
                   merged[i]->mFirstToken,
                   merged[i]->mLastToken,
                   true);
  }
}

} // namespace mozilla
