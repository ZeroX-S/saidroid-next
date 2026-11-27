#pragma once
#include "third_party/json.hpp"
#include <map>
#include <regex>
#include <string>
#include <vector>

#ifndef SD_DEFINE_HOST_TEMPLATES
extern template class nlohmann::basic_json<>;
extern template class nlohmann::detail::iter_impl<const nlohmann::json>;
extern template class nlohmann::detail::output_stream_adapter<char>;
extern template class nlohmann::detail::output_string_adapter<char, std::string>;
extern template class nlohmann::detail::json_sax_dom_parser<nlohmann::json>;
extern template class nlohmann::detail::serializer<nlohmann::json>;
extern template class nlohmann::detail::lexer<
    nlohmann::json,
    nlohmann::detail::iterator_input_adapter<std::string::const_iterator>>;
extern template class nlohmann::detail::lexer<
    nlohmann::json,
    nlohmann::detail::iterator_input_adapter<const char*>>;
extern template class nlohmann::detail::parser<
    nlohmann::json,
    nlohmann::detail::iterator_input_adapter<std::string::const_iterator>>;
extern template class nlohmann::detail::parser<
    nlohmann::json,
    nlohmann::detail::iterator_input_adapter<const char*>>;
extern template bool nlohmann::detail::parser<
    nlohmann::json,
    nlohmann::detail::iterator_input_adapter<std::string::const_iterator>>::
    sax_parse_internal<nlohmann::detail::json_sax_dom_parser<nlohmann::json>>(
        nlohmann::detail::json_sax_dom_parser<nlohmann::json>*);
extern template bool nlohmann::detail::parser<
    nlohmann::json,
    nlohmann::detail::iterator_input_adapter<const char*>>::
    sax_parse_internal<nlohmann::detail::json_sax_dom_parser<nlohmann::json>>(
        nlohmann::detail::json_sax_dom_parser<nlohmann::json>*);
extern template class std::basic_regex<char>;
#if defined(__GLIBCXX__)
extern template class std::__detail::_Compiler<std::regex_traits<char>>;
extern template bool std::__detail::__regex_algo_impl<
    std::string::const_iterator,
    std::allocator<std::sub_match<std::string::const_iterator>>,
    char, std::regex_traits<char>>(
    std::string::const_iterator, std::string::const_iterator,
    std::match_results<std::string::const_iterator>&,
    const std::basic_regex<char>&, std::regex_constants::match_flag_type,
    std::__detail::_RegexExecutorPolicy, bool);
#endif
#endif
