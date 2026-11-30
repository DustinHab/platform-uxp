/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* computed CSS Variable values */

#ifndef mozilla_CSSVariableValues_h
#define mozilla_CSSVariableValues_h

#include "nsCSSScanner.h"
#include "nsDataHashtable.h"
#include "nsString.h"
#include "nsTArray.h"
#include "mozilla/RefPtr.h"

namespace mozilla {

class CSSVariableResolver;

/**
 * The computed variables of a style context.
 *
 * Variables live in a chain of reference counted layers: copying an object
 * shares its layers, and changing a copy adds a layer with just the changed
 * variables on top of the shared ones. An element that sets one custom
 * property thus no longer copies every inherited variable (pages with design
 * tokens inherit hundreds of them). The chain is flattened again once it
 * gets deeper than a few layers, so lookups stay cheap.
 */
class CSSVariableValues
{
public:
  CSSVariableValues();
  CSSVariableValues(const CSSVariableValues& aOther);
  ~CSSVariableValues();
  CSSVariableValues& operator=(const CSSVariableValues& aOther);

  bool operator==(const CSSVariableValues& aOther) const;
  bool operator!=(const CSSVariableValues& aOther) const
    { return !(*this == aOther); }

  /**
   * Gets the value of a variable in this set of computed variables.
   *
   * @param aName The variable name (not including any "--" prefix that would
   *   be part of the custom property name).
   * @param aValue Out parameter into which the value of the variable will
   *   be stored.
   * @return Whether a variable with the given name was found.  When false
   *   is returned, aValue will not be modified.
   */
  bool Get(const nsAString& aName, nsString& aValue) const;

  /**
   * Gets the value of a variable in this set of computed variables, along
   * with information on the types of tokens that appear at the start and
   * end of the token stream.
   *
   * @param aName The variable name (not including any "--" prefix that would
   *   be part of the custom property name).
   * @param aValue Out parameter into which the value of the variable will
   *   be stored.
   * @param aFirstToken The type of token at the start of the variable value.
   * @param aLastToken The type of token at the en of the variable value.
   * @return Whether a variable with the given name was found.  When false
   *   is returned, aValue, aFirstToken and aLastToken will not be modified.
   */
  bool Get(const nsAString& aName,
           nsString& aValue,
           nsCSSTokenSerializationType& aFirstToken,
           nsCSSTokenSerializationType& aLastToken) const;

  /**
   * Gets the name of the variable at the given index.
   *
   * Variables on this object are ordered, and that order is just determined
   * based on the order that they are added to the object.  A consistent
   * ordering is required for CSSDeclaration objects in the DOM.
   * CSSDeclarations expose property names as indexed properties, which need to
   * be stable.
   *
   * @param aIndex The index of the variable to get.
   * @param aName Out parameter into which the name of the variable will be
   *   stored.
   */
  void GetVariableAt(size_t aIndex, nsAString& aName) const;

  /**
   * Gets the number of variables stored on this object.
   */
  size_t Count() const;

  /**
   * Adds or modifies an existing entry in this set of variable values.
   *
   * @param aName The variable name (not including any "--" prefix that would
   *   be part of the custom property name) whose value is to be set.
   * @param aValue The variable value.
   * @param aFirstToken The type of token at the start of the variable value.
   * @param aLastToken The type of token at the en of the variable value.
   */
  void Put(const nsAString& aName,
           nsString aValue,
           nsCSSTokenSerializationType aFirstToken,
           nsCSSTokenSerializationType aLastToken);

  /**
   * Removes an entry in this set of variable values.
   */
  void Remove(const nsAString& aName);

  /**
   * Copies the variables from this object into aResolver, marking them as
   * computed, inherited values.
   */
  void AddVariablesToResolver(CSSVariableResolver* aResolver) const;

  /**
   * Whether this object and aOther share all their variables, i.e. one is an
   * unchanged copy of the other.
   */
  bool SharesVariablesWith(const CSSVariableValues& aOther) const
    { return mLayer == aOther.mLayer; }

  /**
   * Whether this object and aOther share their variables or were recently
   * found to hold the same ones (a cheap check; false says nothing).
   */
  bool KnownToEqual(const CSSVariableValues& aOther) const
  {
    return mLayer == aOther.mLayer ||
           (mLayer && aOther.mLayer && KnownEqual(mLayer, aOther.mLayer));
  }

private:
  struct Variable
  {
    Variable()
      : mFirstToken(eCSSTokenSerialization_Nothing)
      , mLastToken(eCSSTokenSerialization_Nothing)
      , mRemoved(false)
    {}

    Variable(const nsAString& aVariableName,
             nsString aValue,
             nsCSSTokenSerializationType aFirstToken,
             nsCSSTokenSerializationType aLastToken)
      : mVariableName(aVariableName)
      , mValue(aValue)
      , mFirstToken(aFirstToken)
      , mLastToken(aLastToken)
      , mRemoved(false)
    {}

    nsString mVariableName;
    nsString mValue;
    nsCSSTokenSerializationType mFirstToken;
    nsCSSTokenSerializationType mLastToken;
    // Removed in this layer although a lower layer may have it.
    bool mRemoved;
  };

  struct Key;
  class NameEntry;
  class Layer;

  /** The visible variable called aName, or null. */
  const Variable* Find(const nsAString& aName) const;

  /** The top layer, made private to this object first if it is shared. */
  Layer* MutableTop();

  /** A new single layer with all visible variables of this object. */
  Layer* NewFlattenedLayer() const;

  /** All visible variables in index order (cached on the top layer). */
  const nsTArray<const Variable*>& Merged() const;

  /**
   * Whether every variable set in our top layer has the same visible value
   * in aOther.
   */
  bool TopVariablesMatch(const CSSVariableValues& aOther) const;

  /**
   * Recently compared layers that hold the same visible variables. When an
   * element's variables are computed again into a new but equal layer, the
   * old and new variables of every descendant that inherits them get
   * compared during the restyle; remembering the result keeps that from
   * costing a walk over all variables for each of them. The pairs hold
   * references, so their layers can neither change (only unshared layers
   * change in place) nor be freed and reused.
   */
  static bool KnownEqual(const Layer* aA, const Layer* aB);
  static void RememberEqual(Layer* aA, Layer* aB);
  static const uint32_t kEqualPairs = 8;
  static Layer* sEqualLayers[2 * kEqualPairs];
  static uint32_t sNextEqualPair;

  RefPtr<Layer> mLayer;
};

} // namespace mozilla

#endif
