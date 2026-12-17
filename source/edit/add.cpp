#include "dxfio/edit/add.hpp"

#include "entities/io.hpp"
#include "held.hpp"
#include "masked.hpp"
#include "seeding.hpp"

#include "dxfio/view.hpp"

#include <algorithm>
#include <concepts>
#include <format>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace DxfIO::Edit
{
  namespace
  {
    constexpr std::string_view Model = "*Model_Space";
    constexpr std::string_view Paper = "*Paper_Space";

    auto Owner(const Drawing &drawing, std::string_view space) -> Handle
    {
      const auto *found = View::Record(drawing.BlockRecord, space);
      return found == nullptr ? Handle{} : found->Record.Base.Self;
    }

    auto After(Handle one) -> Handle
    {
      return Handle{.Value = one.Value + 1};
    }

    template <class ChildT>
    void Sealed(const Entities::Record &parent, Entities::Sequence<ChildT> &chain)
    {
      if (chain.Closing)
      {
        return;
      }
      Entities::Record record = parent;
      record.Base             = {};
      chain.Closing           = Boxed{Entities::SeqEnd{.Record = std::move(record)}};
    }

    /**
     *  Gives a POLYLINE, and an INSERT whose attributes follow it, the SEQEND the file needs after
     *  them when they have none, on their own layer, and says an INSERT's attributes follow it:
     *  else the file reads them on their own. A POLYLINE's vertices take the flags its kind asks,
     *  else AutoCAD reads them as another kind's.
     */
    void Closed(Entity &one)
    {
      std::visit(
          [](auto &kind) -> void
          {
            if constexpr (requires { kind.Attributes.Children; })
            {
              kind.Follows = kind.Follows || !kind.Attributes.Children.empty();
              if (kind.Follows)
              {
                Sealed(kind.Record, kind.Attributes);
              }
            }
            if constexpr (requires { kind.Vertices.Children; })
            {
              for (Entities::Vertex &vertex : kind.Vertices.Children)
              {
                vertex.Flags = Entities::Asked(kind, vertex);
              }
              Sealed(kind.Record, kind.Vertices);
            }
          },
          one);
    }

    constexpr int Attributed = 2;

    /**
     *  Flags a block that takes an ATTDEF as holding attribute definitions, as AutoCAD does, else
     *  its inserts ignore them.
     */
    void Tagged(Blocks::Definition *block, const Entity &one)
    {
      if (block != nullptr
          && Entities::Attributing(one)
          && Masked(block->Block.Flags, Attributed) == 0)
      {
        block->Block.Flags += Attributed;
      }
    }

    auto Clash(const Drawing &drawing, std::span<const Handle> used) -> Handle
    {
      Handle clash{};
      if (!used.empty())
      {
        Held<HeldKind::Identities>(drawing,
                                   [used, &clash](Handle one) -> void
                                   {
                                     if (!clash && std::ranges::binary_search(used, one))
                                     {
                                       clash = one;
                                     }
                                   });
      }
      return clash;
    }

    auto Taken(Handle one) -> std::unexpected<Failure>
    {
      return std::unexpected{Failure{.Code = FailureCode::Exists,
                                     .What = std::format("handle {} exists", HexOf(one))}};
    }

    auto Owned(Drawing &drawing, Entity &one, Handle owner) -> std::expected<Handle, Failure>
    {
      std::vector<Handle> used;
      Held(one,
           [&used](Handle self) -> void
           {
             if (self)
             {
               used.push_back(self);
             }
           });
      std::ranges::sort(used);
      if (const auto repeat = std::ranges::adjacent_find(used); repeat != used.end())
      {
        return Taken(*repeat);
      }
      if (const Handle clash = Clash(drawing, used))
      {
        return Taken(clash);
      }
      const auto first = Seeded(drawing);
      if (!first)
      {
        return std::unexpected{first.error()};
      }

      Seed handles{first->Next(), std::move(used)};
      Closed(one);
      Entities::Own(one, handles, owner);
      bool missing = false;
      Held(one, [&missing](Handle self) -> void { missing |= !self; });
      if (missing)
      {
        return std::unexpected{
            Failure{.Code = FailureCode::Refused, .What = "no handle left past the last one"}};
      }
      Moved(drawing, std::max(handles.Next(), After(Entities::Top(one))));
      return BaseOf(one).Self;
    }

    template <auto Member, class RecordT>
    auto Listed(Drawing &drawing, RecordT one, std::string_view kind)
        -> std::expected<Handle, Failure>
    {
      auto &table = drawing.*Member;
      if (one.Record.Name.empty())
      {
        return std::unexpected{Failure{.Code = FailureCode::Refused,
                                       .What = std::format("{} with no name refused", kind)}};
      }
      if constexpr (!std::same_as<RecordT, Tables::VPort>)
      {
        if (View::Record(table, one.Record.Name) != nullptr)
        {
          return std::unexpected{
              Failure{.Code = FailureCode::Exists,
                      .What = std::format("{} {} exists", kind, one.Record.Name)}};
        }
      }
      const Handle supplied = one.Record.Base.Self;
      if (supplied && Clash(drawing, std::span{&supplied, 1}))
      {
        return Taken(supplied);
      }
      return Seeded(drawing).transform(
          [&drawing, &table, &one](Seed handles) -> Handle
          {
            DxfIO::Base &base = one.Record.Base;
            if (!base.Self)
            {
              base.Self = handles.Take();
            }
            base.Owner       = table.Control.Base.Self;
            const Handle out = base.Self;
            Moved(drawing, std::max(handles.Next(), After(out)));
            table.Records.push_back(std::move(one));
            table.Control.Count =
                std::max(table.Control.Count, static_cast<int>(table.Records.size()));
            return out;
          });
    }
  } // namespace

  auto Add(Drawing &drawing, Entity one, Space space) -> std::expected<Handle, Failure>
  {
    const bool   paper = space == Space::Paper;
    const Handle owner = Owner(drawing, paper ? Paper : Model);
    return Owned(drawing, one, owner)
        .transform(
            [&drawing, &one, paper, owner](Handle self) -> Handle
            {
              if (paper)
              {
                Entities::Claim(one, owner);
              }
              Tagged(View::Block(drawing, paper ? Paper : Model), one);
              drawing.Entities.push_back(std::move(one));
              return self;
            });
  }

  auto Add(Drawing &drawing, Entity one, std::string_view block) -> std::expected<Handle, Failure>
  {
    if (View::Matches(block, Model))
    {
      return Add(drawing, std::move(one), Space::Model);
    }
    if (View::Matches(block, Paper))
    {
      return Add(drawing, std::move(one), Space::Paper);
    }
    Blocks::Definition *found = View::Block(drawing, block);
    if (found == nullptr)
    {
      return std::unexpected{
          Failure{.Code = FailureCode::Missing, .What = std::format("block {} missing", block)}};
    }
    const Handle owner = found->Block.Record.Base.Owner;
    return Owned(drawing, one, owner)
        .transform(
            [found, &one, owner](Handle self) -> Handle
            {
              if (found->Block.Record.Paper)
              {
                Entities::Claim(one, owner);
              }
              Tagged(found, one);
              found->Entities.push_back(std::move(one));
              return self;
            });
  }

  auto AddBlock(Drawing &drawing, std::string_view name) -> std::expected<Handle, Failure>
  {
    if (name.empty())
    {
      return std::unexpected{
          Failure{.Code = FailureCode::Refused, .What = "block with no name refused"}};
    }
    if (View::Block(drawing, name) != nullptr)
    {
      return std::unexpected{
          Failure{.Code = FailureCode::Exists, .What = std::format("block {} exists", name)}};
    }
    const bool recorded = View::Record(drawing.BlockRecord, Model) != nullptr;
    return Seeded(drawing).transform(
        [&drawing, name, recorded](Seed handles) -> Handle
        {
          Handle owner{};
          if (recorded)
          {
            Tables::BlockRecord record{};
            record.Record.Base.Self  = handles.Take();
            record.Record.Base.Owner = drawing.BlockRecord.Control.Base.Self;
            record.Record.Name       = std::string{name};
            owner                    = record.Record.Base.Self;
            drawing.BlockRecord.Records.push_back(std::move(record));
            drawing.BlockRecord.Control.Count =
                std::max(drawing.BlockRecord.Control.Count,
                         static_cast<int>(drawing.BlockRecord.Records.size()));
          }
          Blocks::Definition block{};
          block.Block.Record.Base.Self   = handles.Take();
          block.Block.Record.Base.Owner  = owner;
          block.Block.Name               = std::string{name};
          block.EndBlk.Record.Base.Self  = handles.Take();
          block.EndBlk.Record.Base.Owner = owner;
          const Handle out               = block.Block.Record.Base.Self;
          drawing.Blocks.push_back(std::move(block));
          Moved(drawing, handles.Next());
          return out;
        });
  }

  auto Add(Drawing &drawing, Tables::VPort one) -> std::expected<Handle, Failure>
  {
    return Listed<&Drawing::VPort>(drawing, std::move(one), "viewport");
  }

  auto Add(Drawing &drawing, Tables::LType one) -> std::expected<Handle, Failure>
  {
    return Listed<&Drawing::LType>(drawing, std::move(one), "linetype");
  }

  auto Add(Drawing &drawing, Tables::Layer one) -> std::expected<Handle, Failure>
  {
    if (const Tables::Layer *zero = View::Record(drawing.Layer, "0"))
    {
      one.Style    = one.Style ? one.Style : zero->Style;
      one.Material = one.Material ? one.Material : zero->Material;
    }
    return Listed<&Drawing::Layer>(drawing, std::move(one), "layer");
  }

  auto Add(Drawing &drawing, Tables::Style one) -> std::expected<Handle, Failure>
  {
    return Listed<&Drawing::Style>(drawing, std::move(one), "text style");
  }

  auto Add(Drawing &drawing, Tables::View one) -> std::expected<Handle, Failure>
  {
    return Listed<&Drawing::View>(drawing, std::move(one), "view");
  }

  auto Add(Drawing &drawing, Tables::Ucs one) -> std::expected<Handle, Failure>
  {
    return Listed<&Drawing::Ucs>(drawing, std::move(one), "ucs");
  }

  auto Add(Drawing &drawing, Tables::AppId one) -> std::expected<Handle, Failure>
  {
    return Listed<&Drawing::AppId>(drawing, std::move(one), "application");
  }

  auto Add(Drawing &drawing, Tables::DimStyle one) -> std::expected<Handle, Failure>
  {
    return Listed<&Drawing::DimStyle>(drawing, std::move(one), "dimension style");
  }
} // namespace DxfIO::Edit
