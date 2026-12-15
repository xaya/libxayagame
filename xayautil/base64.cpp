// Copyright (C) 2019-2026 The Xaya developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "base64.hpp"

#include <openssl/evp.h>

#include <glog/logging.h>

#include <cstddef>
#include <limits>
#include <sstream>
#include <vector>

namespace xaya
{

namespace internal
{

/**
 * Checks if a given character is a base64 alphabet character.
 *
 * This method is not in an anonymous namespace and used by the unit test.
 * It is not officially part of the public interface, though.
 */
bool
IsBase64Char (const char c)
{
  if (c >= '0' && c <= '9')
    return true;
  if (c >= 'A' && c <= 'Z')
    return true;
  if (c >= 'a' && c <= 'z')
    return true;

  return (c == '+' || c == '/' || c == '=');
}

}

std::string
EncodeBase64 (const std::string& data)
{
  /* EVP_EncodeBlock uses int for its input and output lengths.  Require that
     both fit, i.e. that the base64 output length (four bytes per three input
     bytes) does not exceed int.  */
  CHECK_LE (data.size (),
            (static_cast<size_t> (std::numeric_limits<int>::max ()) / 4) * 3);

  /* We need an upper bound on the length of the generated data, so that we
     can reserve a buffer large enough.  The output will be four bytes for
     every three in the input, plus newlines every 64 bytes, plus one NUL at
     the end.  By doubling the input data plus some extra bytes in the case
     of very short input, we are certainly above that.  */
  const size_t bufSize = 3 + 2 * data.size ();

  std::vector<unsigned char> encoded(bufSize, 0);
  const int n
      = EVP_EncodeBlock (encoded.data (),
                         reinterpret_cast<const unsigned char*> (data.data ()),
                         static_cast<int> (data.size ()));
  CHECK_GE (n, 0);
  CHECK_LE (n + 1, bufSize);

  /* Strip out all newline characters from the generated string.  */
  std::ostringstream res;
  for (int i = 0; i < n; ++i)
    if (encoded[i] != '\n')
      res << encoded[i];

  return res.str ();
}

bool
DecodeBase64 (const std::string& encoded, std::string& data)
{
  CHECK_LE (encoded.size (), std::numeric_limits<int>::max ());

  if (encoded.size () % 4 != 0)
    {
      LOG (ERROR) << "Base64 data has invalid length " << encoded.size ();
      return false;
    }

  /* OpenSSL's decode silently skips whitespace and trailing non-alphabet
     characters, so we do a strict check that only valid characters are
     present in the input.  */
  for (const auto c : encoded)
    if (!internal::IsBase64Char (c))
      {
        LOG (ERROR) << "Non-alphabet character '" << c << "' in base64 input";
        return false;
      }

  /* EVP_DecodeBlock is quite lenient with respect to padding
     characters.  We want strict rules here, namely only accept 0-2
     padding characters at the very end of the input string (as per
     RFC 4648).  */
  size_t padding = 0;
  for (const char c : encoded)
    {
      if (c != '=')
        {
          if (padding > 0)
            {
              LOG (ERROR) << "Padding in the middle of base64 data";
              return false;
            }
          continue;
        }

      ++padding;
    }
  if (padding >= 3)
    {
      LOG (ERROR) << "Too many padding characters in base64 data";
      return false;
    }

  /* The output data will have a length of three bytes for every four input
     characters.  */
  const size_t outputSize = encoded.size () / 4 * 3;
  data.resize (outputSize);

  const unsigned char* in
      = reinterpret_cast<const unsigned char*> (encoded.data ());
  unsigned char* out = reinterpret_cast<unsigned char*> (&data[0]);
  const int n = EVP_DecodeBlock (out, in,
                                 static_cast<int> (encoded.size ()));
  if (n == -1)
    {
      LOG (ERROR) << "OpenSSL base64 decode returned error";
      return false;
    }
  CHECK_EQ (n, outputSize);

  /* Strip the zero padding bytes off the end.  There will be as many padding
     bytes as there were "=" characters at the end of encoded.  */
  if (n == 0)
    CHECK_EQ (padding, 0);
  else
    {
      CHECK_LT (padding, data.size ());
      data.resize (data.size () - padding);
    }

  /* Require the input to be the canonical encoding of the decoded data.
     This in particular rejects non-zero padding bits that OpenSSL accepts
     silently.  */
  if (EncodeBase64 (data) != encoded)
    {
      LOG (ERROR) << "Base64 data is not in canonical form";
      return false;
    }

  return true;
}

} // namespace xaya
