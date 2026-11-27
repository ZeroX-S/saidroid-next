/* Explicit template instantiations for heavy header-only dependencies used by
 * host-entry.cpp and host-manager.cpp so incremental edits to either unit do
 * not re-codegen nlohmann::json and std::regex on every rebuild. */
#define SD_DEFINE_HOST_TEMPLATES
#include "host-extern-templates.hpp"

template class nlohmann::basic_json<>;
template class nlohmann::detail::iter_impl<const nlohmann::json>;
template class nlohmann::detail::output_stream_adapter<char>;
template class nlohmann::detail::output_string_adapter<char, std::string>;
template class nlohmann::detail::json_sax_dom_parser<nlohmann::json>;
template class nlohmann::detail::serializer<nlohmann::json>;
template class nlohmann::detail::lexer<
    nlohmann::json,
    nlohmann::detail::iterator_input_adapter<std::string::const_iterator>>;
template class nlohmann::detail::lexer<
    nlohmann::json,
    nlohmann::detail::iterator_input_adapter<const char*>>;
template class nlohmann::detail::parser<
    nlohmann::json,
    nlohmann::detail::iterator_input_adapter<std::string::const_iterator>>;
template class nlohmann::detail::parser<
    nlohmann::json,
    nlohmann::detail::iterator_input_adapter<const char*>>;
template bool nlohmann::detail::parser<
    nlohmann::json,
    nlohmann::detail::iterator_input_adapter<std::string::const_iterator>>::
    sax_parse_internal<nlohmann::detail::json_sax_dom_parser<nlohmann::json>>(
        nlohmann::detail::json_sax_dom_parser<nlohmann::json>*);
template bool nlohmann::detail::parser<
    nlohmann::json,
    nlohmann::detail::iterator_input_adapter<const char*>>::
    sax_parse_internal<nlohmann::detail::json_sax_dom_parser<nlohmann::json>>(
        nlohmann::detail::json_sax_dom_parser<nlohmann::json>*);
template class std::basic_regex<char>;
#if defined(__GLIBCXX__)
template class std::__detail::_Compiler<std::regex_traits<char>>;
template bool std::__detail::__regex_algo_impl<
    std::string::const_iterator,
    std::allocator<std::sub_match<std::string::const_iterator>>,
    char, std::regex_traits<char>>(
    std::string::const_iterator, std::string::const_iterator,
    std::match_results<std::string::const_iterator>&,
    const std::basic_regex<char>&, std::regex_constants::match_flag_type,
    std::__detail::_RegexExecutorPolicy, bool);
#endif
